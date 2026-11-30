#include <hive/chain/fork_block_check.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/full_transaction.hpp>
#include <hive/chain/detail/state/account_object_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>

#include <hive/protocol/transaction_util.hpp>

#include <chainbase/chainbase.inl>

#include <algorithm>
#include <optional>
#include <tuple>

namespace hive { namespace chain {

namespace {

using verdict = fork_block_check_result::verdict;

/// The signing key of a witness on a branch, where an operation of the branch set it
struct branch_key
{
  public_key_type key;
  bool            followed = true; ///< false once a change of its key couldn't be followed: the key is not known
};

/// The blocks of a schedule group: of top voted witnesses signed with their keys on the branch, and of other witnesses
struct block_count
{
  uint32_t of_top_voted = 0;
  uint32_t of_others = 0;
  void add( bool is_top_voted, bool keyed )
  {
    if( !is_top_voted )
      ++of_others;
    else if( keyed )
      ++of_top_voted;
  }
  bool carried_by_top_voted() const { return of_others <= of_top_voted; }
};

/// The first block number of the schedule group of block @p block_num, less one
uint32_t group_start_of( uint32_t block_num )
{
  return ( ( block_num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES;
}

} // namespace

/// What the state at the fork point of a branch tells for its check
struct fork_block_checker::fork_point
{
  block_id_type id;
  uint32_t      num = 0;
  /// hardfork_property_object::processed_hardforks at it: the hardforks with a lower number are in force
  uint32_t      hardforks = 0;
  uint32_t      maximum_block_size = 0;
  /// the first block number past the exactly checked schedule groups
  uint32_t      first_unscheduled = 0;
  /// the witnesses of the last schedule at it, the positions of the groups past the exactly checked ones
  uint32_t      positions = 0;
  /// the top voted witnesses at it, set for a block past the exactly checked groups
  const std::set< account_name_type >* top_voted = nullptr;

  bool has_hardfork( uint32_t hardfork ) const { return hardfork < hardforks; }
};

/**
 * What one block of a branch changed, as far as the check of a later block goes, and what is told of the branch up to
 * it. What the blocks below changed is in the summaries of those that changed anything, each kept by the next one
 * above it that did (changed_below). Counts the bytes it takes in the checker's total while it exists
 */
struct fork_block_checker::branch_block
{
  explicit branch_block( std::shared_ptr< size_t > bytes ) : _bytes( std::move( bytes ) ) {}
  branch_block( const branch_block& ) = delete;
  branch_block& operator=( const branch_block& ) = delete;
  ~branch_block();

  block_id_type fork_point_id; ///< none if the branch can't be followed down to our chain
  uint32_t      fork_point_num = 0;
  block_id_type lowest_block_id; ///< the block of the branch built on the fork point (the lowest one reached, without one)
  uint32_t      block_num = 0; ///< none of the fork point
  /// whether the block is signed with the key its witness has on the branch below it (none of the fork point)
  bool          signed_with_key_in_force = false;
  /// whether the transactions of the branch up to the block were read; once not, the keys on the branch are not known
  bool          followed = true;
  /// the operations that change a signing key or may change an authority read on the branch up to the block
  uint32_t      key_operations = 0;
  /// the blocks of its schedule group up to it, past the exactly checked groups
  block_count   group;
  /// the keys the block set, in its order, of the witnesses whose keys an operation changed or may have changed
  std::vector< std::pair< account_name_type, branch_key > > keys;
  /// the transactions of the block that change a signing key or may change an authority: no later copy is applied
  std::vector< protocol::transaction_id_type > transactions;
  /// accounts whose owner or active authority an operation of the block may have changed
  std::vector< account_name_type > changed_authorities;
  /// the summary of the highest block below that changed any of these
  std::shared_ptr< const branch_block > changed_below;

  bool changes() const { return !keys.empty() || !transactions.empty() || !changed_authorities.empty(); }
  /// Adds the bytes it takes, complete, to the checker's total
  void count_bytes()
  {
    keys.shrink_to_fit();
    transactions.shrink_to_fit();
    changed_authorities.shrink_to_fit();
    // with the control block make_shared allocates with it
    const size_t bytes = sizeof( branch_block ) + 2 * sizeof( void* ) +
                         keys.capacity() * sizeof( decltype( keys )::value_type ) +
                         transactions.capacity() * sizeof( protocol::transaction_id_type ) +
                         changed_authorities.capacity() * sizeof( account_name_type );
    *_bytes += bytes - _counted;
    _counted = bytes;
  }

private:
  std::shared_ptr< size_t > _bytes;
  size_t                    _counted = 0;
};

fork_block_checker::branch_block::~branch_block()
{
  *_bytes -= _counted;
  // the summaries below that only this one keeps go one by one, not by a recursion as deep as the branch
  std::shared_ptr< const branch_block > below = std::move( changed_below );
  while( below && below.use_count() == 1 )
  {
    // no one else holds it, and it goes with the next assignment
    std::shared_ptr< const branch_block > next = std::move( const_cast< branch_block& >( *below ).changed_below );
    below = std::move( next );
  }
}

/**
 * The transactions the undo states keep as removed, by id: those that expired since a fork point the state there
 * still knew. Built of the undo states of our chain's blocks, each read once while the undo states keep it
 */
struct fork_block_checker::removed_transactions
{
  /// Reads the undo states of our chain's blocks not read yet, and forgets those no longer kept or replaced
  void refresh( const database& db, fork_block_check_stats& stats );
  /// Whether the state at @p fork_point_num, which the undo states reach back to, knew the transaction @p trx_id
  bool is_known_at( const database& db, const protocol::transaction_id_type& trx_id, uint32_t fork_point_num ) const;

private:
  struct removal
  {
    uint32_t                    revision;
    transaction_object::id_type id;
  };
  /// the revisions read: the block of our chain whose undo state each is, and the transactions it removed
  std::map< uint32_t, std::pair< block_id_type, std::vector< protocol::transaction_id_type > > > _revisions;
  std::multimap< protocol::transaction_id_type, removal > _by_id;
  block_id_type _refreshed_at_head;
};

namespace {

using branch_block = fork_block_checker::branch_block;
using fork_point = fork_block_checker::fork_point;

fork_block_check_result outcome( verdict result, std::string reason )
{
  fork_block_check_result checked;
  checked.result = result;
  checked.reason = std::move( reason );
  return checked;
}

/// The absolute slot of a block at @p timestamp (dynamic_global_property_object::current_aslot): each block advances it
/// by the slots since its parent, so it is the slots of the time plus the same offset on every chain
int64_t absolute_slot( const database& db, fc::time_point_sec timestamp )
{
  const int64_t offset = int64_t( db.get_dynamic_global_properties().get_current_aslot() ) -
                         int64_t( db.head_block_time().sec_since_epoch() / HIVE_BLOCK_INTERVAL );
  return int64_t( timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL ) + offset;
}

/// Whether the block @p id, of number @p num, is one of our chain: the chain of the state's head
bool is_on_our_chain( const database& db, const block_id_type& id, uint32_t num )
{
  const uint32_t head_num = db.head_block_num();
  // the block summaries hold the last 2^16 blocks
  if( num == 0 || num > head_num || head_num - num > 0xffff )
    return false;
  return db.get< block_summary_object >( block_summary_object::id_type( num & 0xffff ) ).block_id == id;
}

/// The witness @p name as it was at @p revision; nullptr if it was no witness then
const witness_object* witness_at( const database& db, const account_name_type& name, int64_t revision )
{
  const witness_object* now = db.find_witness( name );
  return now == nullptr ? nullptr : db.get_index< witness_index >().find_at_revision( now->get_id(), revision );
}

/// Account authorities and witness keys as they were at a revision the undo states reach back to
class authority_getter_at_revision : public protocol::authority_getter_i
{
public:
  authority_getter_at_revision( const database& db, int64_t revision ) : _db( db ), _revision( revision ) {}

  std::optional< protocol::authority > get_active( const std::string& account_name ) const override
  {
    const account_authority_object* auth = find( account_name );
    return auth ? std::optional< protocol::authority >( auth->get_active().to_authority() ) : std::optional< protocol::authority >();
  }
  std::optional< protocol::authority > get_owner( const std::string& account_name ) const override
  {
    const account_authority_object* auth = find( account_name );
    return auth ? std::optional< protocol::authority >( auth->get_owner().to_authority() ) : std::optional< protocol::authority >();
  }
  std::optional< protocol::authority > get_posting( const std::string& account_name ) const override
  {
    const account_authority_object* auth = find( account_name );
    return auth ? std::optional< protocol::authority >( auth->get_posting().to_authority() ) : std::optional< protocol::authority >();
  }
  std::optional< public_key_type > get_witness_key( const std::string& witness_name ) const override
  {
    const witness_object* then = witness_at( _db, witness_name, _revision );
    return then ? std::optional< public_key_type >( then->signing_key ) : std::optional< public_key_type >();
  }

private:
  const account_authority_object* find( const std::string& account_name ) const
  {
    const account_authority_object* auth = _db.find< account_authority_object, by_account >( account_name );
    return auth ? _db.get_index< account_authority_index >().find_at_revision( auth->get_id(), _revision ) : nullptr;
  }

  const database& _db;
  const int64_t   _revision;
};

/// Whether the transaction @p trx is signed so that the active authority of @p account in @p authorities is met, under
/// the rules of the hardforks in force at @p at
bool is_authorized_by_active( const fork_point& at, const authority_getter_at_revision& authorities,
                              const full_transaction_type& trx, const account_name_type& account )
{
  try
  {
    protocol::required_authorities_type required;
    required.required_active.insert( account );
    // the transaction's other operations may need other signatures
    return protocol::has_authorization( at.has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ), true,
                                        required, trx.get_signature_keys(), authorities );
  }
  catch( const fc::exception& )
  {
    return false; // no key can be recovered from a signature, or an authority can't be read
  }
}

/// Whether the transaction @p trx is signed with @p key
bool is_signed_with( const full_transaction_type& trx, const public_key_type& key )
{
  try
  {
    return trx.get_signature_keys().count( key ) != 0;
  }
  catch( const fc::exception& )
  {
    return false;
  }
}

/// Adds to @p accounts those whose owner or active authority @p op may set
void add_accounts_given_authorities( const protocol::operation& op, std::vector< account_name_type >& accounts )
{
  using namespace protocol;
  switch( op.which() )
  {
    case operation::tag< account_update_operation >::value:
    {
      const auto& update = op.get< account_update_operation >();
      if( update.owner || update.active )
        accounts.push_back( update.account );
      break;
    }
    case operation::tag< account_update2_operation >::value:
    {
      const auto& update = op.get< account_update2_operation >();
      if( update.owner || update.active )
        accounts.push_back( update.account );
      break;
    }
    case operation::tag< recover_account_operation >::value:
      accounts.push_back( op.get< recover_account_operation >().account_to_recover );
      break;
    case operation::tag< account_create_operation >::value:
      accounts.push_back( op.get< account_create_operation >().new_account_name );
      break;
    case operation::tag< account_create_with_delegation_operation >::value:
      accounts.push_back( op.get< account_create_with_delegation_operation >().new_account_name );
      break;
    case operation::tag< create_claimed_account_operation >::value:
      accounts.push_back( op.get< create_claimed_account_operation >().new_account_name );
      break;
    default:
      break;
  }
}

/// Whether @p op changes a signing key or may change an authority
bool changes_key_or_authority( const protocol::operation& op )
{
  using namespace protocol;
  switch( op.which() )
  {
    case operation::tag< account_update_operation >::value:
    {
      const auto& update = op.get< account_update_operation >();
      return update.owner || update.active;
    }
    case operation::tag< account_update2_operation >::value:
    {
      const auto& update = op.get< account_update2_operation >();
      return update.owner || update.active;
    }
    case operation::tag< recover_account_operation >::value:
    case operation::tag< account_create_operation >::value:
    case operation::tag< account_create_with_delegation_operation >::value:
    case operation::tag< create_claimed_account_operation >::value:
    case operation::tag< witness_update_operation >::value:
    case operation::tag< witness_set_properties_operation >::value:
      return true;
    default:
      return false;
  }
}

/// The operations of @p block that change a signing key or may change an authority
uint32_t key_operations_of( const full_block_type& block )
{
  uint32_t count = 0;
  for( const auto& trx : block.get_full_transactions() )
    for( const protocol::operation& op : trx->get_transaction().operations )
      count += changes_key_or_authority( op ) ? 1 : 0;
  return count;
}

/// Why the transactions of @p block are not read (see fork_block_checker::check()); empty if they are
std::string why_not_read( const full_block_type& block, const fork_point& at )
{
  if( block.get_uncompressed_block_size() > at.maximum_block_size )
    return "it is larger than the maximum block size at #" + std::to_string( at.num );
  const uint32_t key_operations = key_operations_of( block );
  if( key_operations > FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK )
    return "it has " + std::to_string( key_operations ) + " operations that change signing keys or authorities";
  return {};
}

/// Calls @p visit with the summary @p tip and those below it that changed anything, the highest first, until it
/// returns true; whether it did
template< typename Visit >
bool visit_changes( const branch_block& tip, Visit&& visit )
{
  for( const branch_block* block = tip.changes() ? &tip : tip.changed_below.get(); block != nullptr;
       block = block->changed_below.get() )
    if( visit( *block ) )
      return true;
  return false;
}

/// The signing key of witness @p witness in force after the blocks of @p branch: none if it had no witness object at the
/// fork point and the branch made it none
std::optional< branch_key > key_on_branch( const database& db, const branch_block& branch, const account_name_type& witness )
{
  std::optional< branch_key > set;
  visit_changes( branch, [&]( const branch_block& block )
  {
    const auto itr = std::find_if( block.keys.rbegin(), block.keys.rend(), [&]( const auto& key ) { return key.first == witness; } );
    if( itr != block.keys.rend() )
      set = itr->second;
    return set.has_value();
  } );
  if( set )
    return set;
  if( const witness_object* then = witness_at( db, witness, branch.fork_point_num ) )
    return branch_key{ then->signing_key, true };
  return {};
}

/// Whether a block of @p branch carried the transaction @p trx_id, as one that changes a key or an authority
bool is_on_branch( const branch_block& branch, const protocol::transaction_id_type& trx_id )
{
  return visit_changes( branch, [&]( const branch_block& block )
  {
    return std::find( block.transactions.begin(), block.transactions.end(), trx_id ) != block.transactions.end();
  } );
}

/**
 * Whether the transaction @p trx can be applied in the block @p item of the branch @p below tells (up to its parent),
 * as database::validate_transaction() has it under the hardforks in force at the fork point @p at: not expired at the
 * time of the parent, the head while the block is applied, within the expiration window then, its TaPoS block one of
 * the branch or of our chain at or below the fork point, and not applied before on the branch or on our chain up to
 * the fork point. Its operations are not checked
 */
bool can_be_applied( const database& db, const fork_block_checker::removed_transactions& removed,
                     const full_transaction_type& trx, const item_ptr& item, const branch_block& below, const fork_point& at )
{
  const item_ptr parent = item->prev.lock();
  if( !parent )
    return false;
  const protocol::signed_transaction& transaction = trx.get_transaction();
  const fc::time_point_sec now = parent->get_block_header().timestamp;
  const uint32_t window = at.has_hardfork( HIVE_HARDFORK_1_28_EXPIRATION_TIME ) ? HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION :
                                                                                HIVE_MAX_TIME_UNTIL_EXPIRATION;
  if( transaction.expiration > now + window )
    return false;
  if( at.has_hardfork( HIVE_HARDFORK_0_9 ) ? now >= transaction.expiration : now > transaction.expiration )
    return false;

  // the block summary of ref_block_num holds the last block of that number modulo 2^16 at or below the parent
  const uint32_t parent_num = parent->get_block_num();
  const uint32_t ref_num = parent_num - ( ( parent_num - transaction.ref_block_num ) & 0xffff );
  block_id_type ref_id;
  if( ref_num > at.num && ref_num <= parent_num )
  {
    item_ptr ref = parent;
    while( ref && ref->get_block_num() > ref_num )
      ref = ref->prev.lock();
    if( !ref )
      return false;
    ref_id = ref->get_block_id();
  }
  else
  {
    const block_summary_object* summary = db.get_index< block_summary_index >().find_at_revision(
      block_summary_object::id_type( transaction.ref_block_num ), at.num );
    if( summary == nullptr )
      return false;
    ref_id = summary->block_id;
  }
  if( transaction.ref_block_prefix != ref_id._hash[ 1 ] )
    return false;

  const protocol::transaction_id_type& trx_id = trx.get_transaction_id();
  return !is_on_branch( below, trx_id ) && !removed.is_known_at( db, trx_id, at.num );
}

/// Whether a change of an authority of @p account, or of one of the accounts in its owner or active authority at the
/// fork point, may have been made on @p branch, so that a transaction it signs can't be told valid
bool is_authority_changed( const branch_block& branch, const authority_getter_at_revision& authorities,
                           const account_name_type& account )
{
  std::set< account_name_type > accounts{ account };
  for( const std::optional< protocol::authority >& auth : { authorities.get_owner( account ), authorities.get_active( account ) } )
    if( auth )
      for( const auto& [ name, weight ] : auth->account_auths )
        accounts.insert( name );
  return visit_changes( branch, [&]( const branch_block& block )
  {
    return std::any_of( block.changed_authorities.begin(), block.changed_authorities.end(),
                        [&]( const account_name_type& name ) { return accounts.count( name ) != 0; } );
  } );
}

/// Reads into @p summary, of the block @p item on the branch it tells, what the transactions of the block change
void read_transactions( const database& db, const fork_block_checker::removed_transactions& removed, const item_ptr& item,
                        branch_block& summary, const fork_point& at, const authority_getter_at_revision& authorities )
{
  for( const auto& trx : item->full_block->get_full_transactions() )
  {
    const auto& operations = trx->get_transaction().operations;
    if( std::none_of( operations.begin(), operations.end(), changes_key_or_authority ) )
      continue;
    // the transactions before it in the block count as of the branch below it
    if( !can_be_applied( db, removed, *trx, item, summary, at ) )
      continue;
    summary.transactions.push_back( trx->get_transaction_id() );

    for( const protocol::operation& op : operations )
    {
      if( op.which() == protocol::operation::tag< protocol::witness_update_operation >::value )
      {
        const auto& update = op.get< protocol::witness_update_operation >();
        // a witness the branch made one is told by the key set for it, followed or not
        if( is_authorized_by_active( at, authorities, *trx, update.owner ) )
          summary.keys.emplace_back( update.owner, branch_key{ update.block_signing_key, true } );
        else if( is_authority_changed( summary, authorities, update.owner ) )
          summary.keys.emplace_back( update.owner, branch_key{ public_key_type(), false } );
      }
      else if( op.which() == protocol::operation::tag< protocol::witness_set_properties_operation >::value )
      {
        const auto& set_properties = op.get< protocol::witness_set_properties_operation >();
        const auto key_itr = set_properties.props.find( "key" );
        const auto new_key_itr = set_properties.props.find( "new_signing_key" );
        if( key_itr == set_properties.props.end() || new_key_itr == set_properties.props.end() )
          continue;
        try
        {
          public_key_type key;
          fc::raw::unpack_from_vector( key_itr->second, key );
          public_key_type new_key;
          fc::raw::unpack_from_vector( new_key_itr->second, new_key );
          const std::optional< branch_key > in_force = key_on_branch( db, summary, set_properties.owner );
          // as witness_set_properties_evaluator has it: 'key' is the witness's signing key then, and signed it
          if( !in_force || !in_force->followed || in_force->key != key || !is_signed_with( *trx, key ) )
            continue;
          summary.keys.emplace_back( set_properties.owner, branch_key{ new_key, true } );
        }
        catch( const fc::exception& )
        {
          // a property that doesn't unpack sets nothing
        }
      }
      else
        add_accounts_given_authorities( op, summary.changed_authorities );
    }
  }
}

/// The summary of the block @p item built on the branch @p below tells; @p bytes counts the bytes it takes
std::shared_ptr< const branch_block > summarize_block( const database& db, const fork_block_checker::removed_transactions& removed,
  const item_ptr& item, const std::shared_ptr< const branch_block >& below, const fork_point& at,
  const authority_getter_at_revision& authorities, const std::shared_ptr< size_t >& bytes )
{
  auto summary = std::make_shared< branch_block >( bytes );
  summary->fork_point_id = below->fork_point_id;
  summary->fork_point_num = below->fork_point_num;
  summary->lowest_block_id = below->lowest_block_id;
  summary->block_num = item->get_block_num();
  summary->followed = below->followed;
  summary->key_operations = below->key_operations;
  summary->changed_below = below->changes() ? below : below->changed_below;
  const account_name_type& witness = item->get_block_header().witness;
  if( summary->followed )
  {
    try
    {
      const std::optional< branch_key > in_force = key_on_branch( db, *below, witness );
      summary->signed_with_key_in_force = in_force && in_force->followed && in_force->key == item->full_block->get_signing_key();
    }
    catch( const fc::exception& )
    {
      // no key is recovered from its signature
    }
  }
  if( summary->block_num >= at.first_unscheduled )
  {
    if( below->block_num > group_start_of( summary->block_num ) )
      summary->group = below->group;
    summary->group.add( at.top_voted->count( witness ) != 0, summary->signed_with_key_in_force );
  }

  if( summary->followed )
  {
    const uint32_t key_operations = key_operations_of( *item->full_block );
    if( !why_not_read( *item->full_block, at ).empty() ||
        summary->key_operations + key_operations > FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BRANCH )
      summary->followed = false;
    else
    {
      summary->key_operations += key_operations;
      read_transactions( db, removed, item, *summary, at, authorities );
    }
  }
  summary->count_bytes();
  return summary;
}

/// The current schedule at the fork point @p fork_point_num, or with @p future the future one, none if it was empty or
/// not there then; @p hardforks are those in force there (see fork_block_checker::fork_point)
const witness_schedule_object* schedule_at_fork_point( const database& db, bool future, uint32_t fork_point_num,
                                                       uint32_t hardforks )
{
  // since the hardfork each reshuffle makes the future schedule the current one; the hardfork created it
  if( future && hardforks <= HIVE_HARDFORK_1_26_FUTURE_WITNESS_SCHEDULE )
    return nullptr;
  const witness_schedule_object& now = future ? db.get_future_witness_schedule_object() : db.get_witness_schedule_object();
  const witness_schedule_object* schedule = db.get_index< witness_schedule_index >().find_at_revision( now.get_id(), fork_point_num );
  return schedule != nullptr && schedule->num_scheduled_witnesses != 0 ? schedule : nullptr;
}

/// What the state at the block @p id, of number @p num, of our chain tells for the check of a branch leaving it there;
/// the undo states reach back to it
fork_point fork_point_at( const database& db, const block_id_type& id, uint32_t num )
{
  fork_point at;
  at.id = id;
  at.num = num;
  const hardfork_property_object* hardforks = db.get_index< hardfork_property_index >().find_at_revision(
    db.get_hardfork_property_object().get_id(), num );
  at.hardforks = hardforks != nullptr ? uint32_t( hardforks->processed_hardforks.size() ) : 0;
  const dynamic_global_property_object* properties = db.get_index< dynamic_global_property_index >().find_at_revision(
    db.get_dynamic_global_properties().get_id(), num );
  at.maximum_block_size = properties != nullptr ? properties->get_maximum_block_size() : 0;
  // the schedule is shuffled after the blocks whose number is a multiple of HIVE_MAX_WITNESSES: that block is the last
  // one of the old schedule
  const uint32_t first_reshuffle = ( num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
  const witness_schedule_object* future = schedule_at_fork_point( db, true, num, at.hardforks );
  at.first_unscheduled = first_reshuffle + 1 + ( future != nullptr ? HIVE_MAX_WITNESSES : 0 );
  // one schedule is in force for the blocks of a group; it has as many witnesses as the last one known at the fork point
  const witness_schedule_object* last = future != nullptr ? future : schedule_at_fork_point( db, false, num, at.hardforks );
  at.positions = last != nullptr ? last->num_scheduled_witnesses : 0;
  return at;
}

fork_block_check_result check_signing_key( const full_block_type& block, const public_key_type& signing_key,
                                           const branch_key& in_force )
{
  const account_name_type witness_name = block.get_block_header().witness;
  if( in_force.followed && in_force.key == signing_key )
    return {};
  if( !in_force.followed )
    return outcome( verdict::unchecked, "the signing key of witness " + std::string( witness_name ) + " was changed on "
                                        "the branch with an authority that may have changed on the branch" );
  return outcome( verdict::unchecked, "it is not signed with the key witness " + std::string( witness_name ) +
                                      " has on the branch" );
}

/**
 * The exact schedule check of @p block (see fork_block_checker::check()), in the first two schedule groups after the
 * fork point @p at: passed or violates; unswitchable without a schedule at the fork point.  Passed past those groups
 */
fork_block_check_result check_schedule( const database& db, const full_block_type& block, const fork_point& at )
{
  const witness_schedule_object* current = schedule_at_fork_point( db, false, at.num, at.hardforks );
  if( current == nullptr )
    return outcome( verdict::unswitchable, "no witness schedule is kept for #" + std::to_string( at.num ) );
  const witness_schedule_object* future = schedule_at_fork_point( db, true, at.num, at.hardforks );
  const account_name_type witness_name = block.get_block_header().witness;
  const uint32_t block_num = block.get_block_num();
  const int64_t slot = absolute_slot( db, block.get_block_header().timestamp );
  if( slot < 0 )
    return outcome( verdict::violates, "its time is before the first block" );

  const uint32_t first_reshuffle = ( at.num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
  const witness_schedule_object* exact = nullptr;
  if( block_num <= first_reshuffle )
    exact = current;
  else if( block_num <= first_reshuffle + HIVE_MAX_WITNESSES )
    exact = future;
  if( exact != nullptr )
  {
    const account_name_type& scheduled = exact->current_shuffled_witnesses[ slot % exact->num_scheduled_witnesses ];
    if( scheduled == witness_name )
      return {};
    return outcome( verdict::violates, "its slot is one of witness " + std::string( scheduled ) + ", not of " +
                                       std::string( witness_name ) );
  }
  return {};
}

/// Why the schedule group of @p group's counts is not carried by the top voted witnesses (see check())
std::string not_carried( const block_count& group, const char* of_top_voted )
{
  return "its schedule group has " + std::to_string( group.of_others ) + " blocks of witnesses outside the " +
         std::to_string( FORK_BLOCK_TOP_VOTED_WITNESSES ) + " with the most votes, and " +
         std::to_string( group.of_top_voted ) + " of them" + of_top_voted;
}

/**
 * The order of the schedule group of @p block, on @p parent, past the exactly checked groups after the fork point @p at,
 * and its share of the top voted witnesses, told from the block headers alone, as if every block of a top voted
 * witness were signed with its key (see fork_block_checker::check()): passed or unchecked
 */
fork_block_check_result check_group_order( const database& db, const full_block_type& block, const item_ptr& parent,
                                           const fork_point& at )
{
  const account_name_type witness_name = block.get_block_header().witness;
  const int64_t slot = absolute_slot( db, block.get_block_header().timestamp );
  const uint32_t group_start = group_start_of( block.get_block_num() );
  block_count group;
  group.add( at.top_voted->count( witness_name ) != 0, true );
  // all of the group's blocks are above the fork point
  for( item_ptr item = parent; item && item->get_block_num() > group_start; item = item->prev.lock() )
  {
    const account_name_type other_name = item->get_block_header().witness;
    const int64_t other_slot = absolute_slot( db, item->get_block_header().timestamp );
    const bool same_position = other_slot >= 0 && other_slot % at.positions == slot % at.positions;
    if( same_position != ( other_name == witness_name ) )
      return outcome( verdict::unchecked, same_position ?
        "its slot is at the position of witness " + std::string( other_name ) + " in the schedule of block #" +
          std::to_string( item->get_block_num() ) :
        "witness " + std::string( witness_name ) + " has another position in the schedule of block #" +
          std::to_string( item->get_block_num() ) );
    group.add( at.top_voted->count( other_name ) != 0, true );
  }
  if( !group.carried_by_top_voted() )
    return outcome( verdict::unchecked, not_carried( group, "" ) );
  return {};
}

/// Whether @p stored_at_height, the blocks at the height of @p block, leave room for it as a checked block of another
/// branch (see MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT): one per witness, and so many in all
fork_block_check_result check_blocks_at_height( const database& db, const full_block_type& block,
                                                const std::vector< item_ptr >& stored_at_height )
{
  const account_name_type& witness_name = block.get_block_header().witness;
  uint32_t checked = 0;
  for( const item_ptr& other : stored_at_height )
  {
    if( other->unchecked || other->get_block_id() == block.get_block_id() ||
        is_on_our_chain( db, other->get_block_id(), other->get_block_num() ) )
      continue;
    if( other->get_block_header().witness == witness_name )
      return outcome( verdict::unchecked, "witness " + std::string( witness_name ) + " signed block " +
                                          other->get_block_id().str() + " of another branch at its height too" );
    ++checked;
  }
  if( checked >= MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT )
    return outcome( verdict::unchecked, std::to_string( checked ) + " blocks of other branches are stored at its height" );
  return {};
}

/// The bytes an entry of the kept summaries takes besides its summary: its map node (the id, the summary's pointer and
/// the use's iterator, and the tree's links) and its node in the order of use (the id and the list's links)
constexpr size_t KEPT_SUMMARY_ENTRY_BYTES = ( sizeof( block_id_type ) + 3 * sizeof( void* ) + 4 * sizeof( void* ) ) +
                                            ( sizeof( block_id_type ) + 2 * sizeof( void* ) );

} // namespace

void fork_block_checker::removed_transactions::refresh( const database& db, fork_block_check_stats& stats )
{
  const block_id_type head_id = db.head_block_id();
  if( head_id == _refreshed_at_head )
    return;
  const auto& index = db.get_index< transaction_index >();
  const uint32_t head_num = db.head_block_num();
  // the undo state of a revision up to the head's is the one of our chain's block of that number
  for( auto itr = _revisions.begin(); itr != _revisions.end(); )
  {
    const uint32_t revision = itr->first;
    if( revision <= head_num && index.reaches_back_to( revision - 1 ) && is_on_our_chain( db, itr->second.first, revision ) )
    {
      ++itr;
      continue;
    }
    for( const protocol::transaction_id_type& trx_id : itr->second.second )
    {
      auto [ begin, end ] = _by_id.equal_range( trx_id );
      while( begin != end )
        begin = begin->second.revision == revision ? _by_id.erase( begin ) : std::next( begin );
    }
    itr = _revisions.erase( itr );
  }
  for( uint32_t revision = head_num; revision > 0 && index.reaches_back_to( revision - 1 ); --revision )
  {
    if( _revisions.count( revision ) != 0 )
      continue;
    auto& [ block_id, trx_ids ] = _revisions[ revision ];
    block_id = db.get< block_summary_object >( block_summary_object::id_type( revision & 0xffff ) ).block_id;
    index.for_each_removed_at_revision( revision, [&]( const transaction_object& trx )
    {
      trx_ids.push_back( trx.trx_id );
      _by_id.emplace( trx.trx_id, removal{ revision, trx.get_id() } );
      ++stats.removed_transactions_read;
    } );
  }
  _refreshed_at_head = head_id;
}

bool fork_block_checker::removed_transactions::is_known_at( const database& db, const protocol::transaction_id_type& trx_id,
                                                            uint32_t fork_point_num ) const
{
  const auto& index = db.get_index< transaction_index >();
  if( const transaction_object* known = db.find< transaction_object, by_trx_id >( trx_id ) )
    if( index.find_at_revision( known->get_id(), fork_point_num ) != nullptr )
      return true;
  // expired since
  for( auto [ itr, end ] = _by_id.equal_range( trx_id ); itr != end; ++itr )
    if( itr->second.revision > fork_point_num && index.find_at_revision( itr->second.id, fork_point_num ) != nullptr )
      return true;
  // the undo states above the head's, of the pending transactions, which are not read into the index
  bool known = false;
  for( int64_t revision = int64_t( db.head_block_num() ) + 1; revision <= index.revision() && !known; ++revision )
    index.for_each_removed_at_revision( revision, [&]( const transaction_object& trx )
    {
      known = known || ( trx.trx_id == trx_id && index.find_at_revision( trx.get_id(), fork_point_num ) != nullptr );
    } );
  return known;
}

fork_block_checker::fork_block_checker( size_t cached_bytes )
  : _max_cached_bytes( cached_bytes ), _summary_bytes( std::make_shared< size_t >( 0 ) ),
    _removed_transactions( std::make_unique< removed_transactions >() )
{
}

fork_block_checker::~fork_block_checker() = default;

size_t fork_block_checker::cached_bytes() const
{
  return *_summary_bytes + _summaries.size() * KEPT_SUMMARY_ENTRY_BYTES;
}

bool fork_block_checker::is_current( const database& db, const branch_block& summary ) const
{
  return is_on_our_chain( db, summary.fork_point_id, summary.fork_point_num ) &&
         !is_on_our_chain( db, summary.lowest_block_id, summary.fork_point_num + 1 );
}

std::shared_ptr< const branch_block > fork_block_checker::find_summary( const block_id_type& id )
{
  const auto itr = _summaries.find( id );
  if( itr == _summaries.end() )
    return {};
  _summary_use.splice( _summary_use.end(), _summary_use, itr->second.use );
  return itr->second.summary;
}

void fork_block_checker::keep_summary( const block_id_type& id, std::shared_ptr< const branch_block > summary )
{
  const auto itr = _summaries.find( id );
  if( itr != _summaries.end() )
  {
    itr->second.summary = std::move( summary );
    _summary_use.splice( _summary_use.end(), _summary_use, itr->second.use );
  }
  else
  {
    _summary_use.push_back( id );
    _summaries.emplace( id, kept_summary{ std::move( summary ), std::prev( _summary_use.end() ) } );
  }
  // a summary another one keeps stays as long as that one does
  while( cached_bytes() > _max_cached_bytes && !_summary_use.empty() )
  {
    _summaries.erase( _summary_use.front() );
    _summary_use.pop_front();
  }
}

std::shared_ptr< const branch_block > fork_block_checker::summarize_branch( const database& db, const item_ptr& parent,
                                                                           const fork_point* at_fork_point )
{
  // down to a block of our chain, or one whose summary still tells its branch
  std::vector< item_ptr > unsummarized;
  std::shared_ptr< const branch_block > below;
  item_ptr item = parent;
  while( item && !is_on_our_chain( db, item->get_block_id(), item->get_block_num() ) )
  {
    std::shared_ptr< const branch_block > kept = find_summary( item->get_block_id() );
    if( kept && is_current( db, *kept ) )
    {
      below = std::move( kept );
      break;
    }
    unsummarized.push_back( item );
    item = item->prev.lock();
  }
  if( !below )
  {
    auto fork_point_summary = std::make_shared< branch_block >( _summary_bytes );
    if( !unsummarized.empty() )
      fork_point_summary->lowest_block_id = unsummarized.back()->get_block_id();
    if( !item )
      return fork_point_summary;
    fork_point_summary->fork_point_id = item->get_block_id();
    fork_point_summary->fork_point_num = item->get_block_num();
    below = std::move( fork_point_summary );
  }
  if( unsummarized.empty() || at_fork_point == nullptr )
    return below;

  _removed_transactions->refresh( db, _stats );
  const authority_getter_at_revision authorities( db, below->fork_point_num );
  for( auto itr = unsummarized.rbegin(); itr != unsummarized.rend(); ++itr )
  {
    below = summarize_block( db, *_removed_transactions, *itr, below, *at_fork_point, authorities, _summary_bytes );
    ++_stats.summarized_blocks;
    keep_summary( ( *itr )->get_block_id(), below );
  }
  return below;
}

const std::set< account_name_type >& fork_block_checker::top_voted_at( const database& db, const block_id_type& fork_point_id,
                                                                       uint32_t fork_point_num )
{
  for( auto itr = _top_voted.begin(); itr != _top_voted.end(); ++itr )
    if( itr->first == fork_point_id )
    {
      _top_voted.splice( _top_voted.begin(), _top_voted, itr );
      return _top_voted.front().second;
    }
  // the witnesses as they were then, in the order update_witness_schedule4() elects them: the most votes, then the name
  std::vector< std::tuple< share_type, account_name_type, bool > > witnesses;
  const auto& index = db.get_index< witness_index >();
  for( const witness_object& now : index.indices() )
    if( const witness_object* then = index.find_at_revision( now.get_id(), fork_point_num ) )
      witnesses.emplace_back( then->votes, then->owner, then->is_disabled() );
  std::sort( witnesses.begin(), witnesses.end(), []( const auto& a, const auto& b )
  {
    return std::get< 0 >( a ) != std::get< 0 >( b ) ? std::get< 0 >( a ) > std::get< 0 >( b ) : std::get< 1 >( a ) < std::get< 1 >( b );
  } );
  std::set< account_name_type > top_voted;
  for( const auto& [ votes, owner, disabled ] : witnesses )
  {
    if( top_voted.size() == FORK_BLOCK_TOP_VOTED_WITNESSES )
      break;
    if( !disabled )
      top_voted.insert( owner );
  }
  ++_stats.top_voted_computations;
  _top_voted.emplace_front( fork_point_id, std::move( top_voted ) );
  if( _top_voted.size() > FORK_BLOCK_CHECK_CACHED_FORK_POINTS )
    _top_voted.pop_back();
  return _top_voted.front().second;
}

fork_block_check_result fork_block_checker::check( const database& db, const full_block_type& block,
                                                   const item_ptr& parent, const item_ptr& state_head,
                                                   const stored_blocks_at_height& stored_at )
{
  if( !state_head )
    return outcome( verdict::unchecked, "the head of the state is not stored, so there is nothing to check it against" );

  // the fork point first, without reading the branch's transactions
  std::shared_ptr< const branch_block > branch = summarize_branch( db, parent, nullptr );
  const auto unswitchable = [&]( std::string reason )
  {
    fork_block_check_result result = outcome( verdict::unswitchable, std::move( reason ) );
    result.lowest_branch_block = branch->lowest_block_id;
    return result;
  };
  if( branch->fork_point_id == block_id_type() )
    return unswitchable( "its branch leaves our chain below the blocks kept" );
  const uint32_t fork_point_num = branch->fork_point_num;
  if( fork_point_num < db.get_last_irreversible_block_num() )
    return unswitchable( "its branch leaves our chain at #" + std::to_string( fork_point_num ) +
                         ", below the last irreversible block" );
  if( !db.get_index< witness_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< witness_schedule_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< account_authority_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< block_summary_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< transaction_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< hardfork_property_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< dynamic_global_property_index >().reaches_back_to( fork_point_num ) )
    return unswitchable( "the state at #" + std::to_string( fork_point_num ) + ", where its branch leaves our chain, is not kept" );

  // what no state changes
  public_key_type signing_key;
  try
  {
    signing_key = block.get_signing_key();
  }
  catch( const fc::exception& )
  {
    return outcome( verdict::violates, "no key can be recovered from its producer signature" );
  }
  if( block.get_block_header().witness.size() > HIVE_MAX_ACCOUNT_NAME_LENGTH )
    return outcome( verdict::violates, "its producer name is longer than any account name" );
  // as database::validate_block_header() has it: a slot after the parent's
  if( block.get_block_header().timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL <=
      parent->get_block_header().timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL )
    return outcome( verdict::violates, "its slot is not after its parent's" );

  // the exact schedule, then the order and share of the group, before the transactions of the branch are read
  fork_point at = fork_point_at( db, branch->fork_point_id, fork_point_num );
  const fork_block_check_result schedule = check_schedule( db, block, at );
  if( schedule.result != verdict::passed )
    return schedule;
  const bool past_exact_groups = block.get_block_num() >= at.first_unscheduled;
  if( past_exact_groups )
  {
    at.top_voted = &top_voted_at( db, at.id, at.num );
    const fork_block_check_result order = check_group_order( db, block, parent, at );
    if( order.result != verdict::passed )
      return order;
  }
  const std::string not_read = why_not_read( block, at );
  if( !not_read.empty() )
    return outcome( verdict::unchecked, "its transactions are not read, as " + not_read +
                                        ", so the signing keys on its branch are not followed from it on" );

  branch = summarize_branch( db, parent, &at );
  const account_name_type witness_name = block.get_block_header().witness;
  if( !branch->followed )
    return outcome( verdict::unchecked, "the signing keys on its branch are not followed: a block of it has too many "
                                        "operations that change signing keys or authorities, or is too large" );
  const std::optional< branch_key > in_force = key_on_branch( db, *branch, witness_name );
  if( !in_force )
    return outcome( verdict::violates, "witness " + std::string( witness_name ) + " is no witness at #" +
                                       std::to_string( fork_point_num ) + ", nor made one on the branch" );
  const fork_block_check_result key = check_signing_key( block, signing_key, *in_force );
  if( past_exact_groups )
  {
    // only the blocks of its own group count
    block_count group;
    if( branch->block_num > group_start_of( block.get_block_num() ) )
      group = branch->group;
    group.add( at.top_voted->count( witness_name ) != 0, key.result == verdict::passed );
    if( !group.carried_by_top_voted() )
      return outcome( verdict::unchecked, not_carried( group, " signed with their keys" ) );
  }
  if( key.result != verdict::passed )
    return key;
  fork_block_check_result checked = check_blocks_at_height( db, block, stored_at( block.get_block_num() ) );
  if( checked.result != verdict::passed || !past_exact_groups )
    return checked;
  // the order of all of the group's blocks was checked above, and their keys as the branch was summarized
  const uint32_t group_start = group_start_of( block.get_block_num() );
  for( item_ptr item = parent; item && item->get_block_num() > group_start; item = item->prev.lock() )
  {
    if( !item->unchecked )
      continue;
    const std::shared_ptr< const branch_block > summary = find_summary( item->get_block_id() );
    if( summary && is_current( db, *summary ) && summary->signed_with_key_in_force &&
        check_blocks_at_height( db, *item->full_block, stored_at( item->get_block_num() ) ).result == verdict::passed )
      checked.promoted_blocks.push_back( item->get_block_id() );
  }
  return checked;
}

} } // hive::chain
