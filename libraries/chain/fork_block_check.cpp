#include <hive/chain/fork_block_check.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/full_transaction.hpp>
#include <hive/chain/detail/state/account_object_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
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

using branch_keys = std::map< account_name_type, branch_key >;

} // namespace

/// What the branch up to and including one of its blocks changed, as far as the check of a later block goes. The
/// sets and maps are shared with the summary of the block below as long as the block changes nothing in them
struct fork_block_checker::branch_block
{
  block_id_type fork_point_id; ///< none if the branch can't be followed down to our chain
  uint32_t      fork_point_num = 0;
  block_id_type lowest_block_id; ///< the block of the branch built on the fork point (the lowest one reached, without one)
  /// whether the block is signed with the key its witness has on the branch below it (none of the fork point)
  bool          signed_with_key_in_force = false;
  /// the keys the branch set, of the witnesses whose keys an operation of the branch changed or may have changed
  std::shared_ptr< const branch_keys > keys = std::make_shared< branch_keys >();
  /// the witnesses a witness_update_operation of the branch names, whether it counts or not
  std::shared_ptr< const std::set< account_name_type > > updated_witnesses = std::make_shared< std::set< account_name_type > >();
  /// the transactions of the branch that change a signing key or may change an authority: no later copy is applied
  std::shared_ptr< const std::set< protocol::transaction_id_type > > transactions = std::make_shared< std::set< protocol::transaction_id_type > >();
  /// accounts whose owner or active authority an operation of the branch may have changed
  std::shared_ptr< const std::set< account_name_type > > changed_authorities = std::make_shared< std::set< account_name_type > >();
};

namespace {

using branch_block = fork_block_checker::branch_block;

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

/// Whether the transaction @p trx is signed so that the active authority of @p account in @p authorities is met
bool is_authorized_by_active( const database& db, const authority_getter_at_revision& authorities,
                              const full_transaction_type& trx, const account_name_type& account )
{
  try
  {
    protocol::required_authorities_type required;
    required.required_active.insert( account );
    // the transaction's other operations may need other signatures
    return protocol::has_authorization( db.has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ), true,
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
void add_accounts_given_authorities( const protocol::operation& op, std::set< account_name_type >& accounts )
{
  using namespace protocol;
  switch( op.which() )
  {
    case operation::tag< account_update_operation >::value:
    {
      const auto& update = op.get< account_update_operation >();
      if( update.owner || update.active )
        accounts.insert( update.account );
      break;
    }
    case operation::tag< account_update2_operation >::value:
    {
      const auto& update = op.get< account_update2_operation >();
      if( update.owner || update.active )
        accounts.insert( update.account );
      break;
    }
    case operation::tag< recover_account_operation >::value:
      accounts.insert( op.get< recover_account_operation >().account_to_recover );
      break;
    case operation::tag< account_create_operation >::value:
      accounts.insert( op.get< account_create_operation >().new_account_name );
      break;
    case operation::tag< account_create_with_delegation_operation >::value:
      accounts.insert( op.get< account_create_with_delegation_operation >().new_account_name );
      break;
    case operation::tag< create_claimed_account_operation >::value:
      accounts.insert( op.get< create_claimed_account_operation >().new_account_name );
      break;
    default:
      break;
  }
}

/// Whether @p op changes a signing key or may change an authority
bool changes_key_or_authority( const protocol::operation& op )
{
  std::set< account_name_type > accounts;
  add_accounts_given_authorities( op, accounts );
  return !accounts.empty() || op.which() == protocol::operation::tag< protocol::witness_update_operation >::value ||
         op.which() == protocol::operation::tag< protocol::witness_set_properties_operation >::value;
}

/// The signing key of witness @p witness in force after the blocks of the branch that set @p keys: none if it had no
/// witness object at the fork point and the branch made it none
std::optional< branch_key > key_on_branch( const database& db, const branch_keys& keys, const account_name_type& witness,
                                           uint32_t fork_point_num )
{
  const auto itr = keys.find( witness );
  if( itr != keys.end() )
    return itr->second;
  if( const witness_object* then = witness_at( db, witness, fork_point_num ) )
    return branch_key{ then->signing_key, true };
  return {};
}

/// Whether the transaction @p trx was applied on our chain at or below @p fork_point_num (the state then knows it)
bool is_known_at( const database& db, const protocol::transaction_id_type& trx_id, uint32_t fork_point_num )
{
  const auto& index = db.get_index< transaction_index >();
  if( const transaction_object* known = db.find< transaction_object, by_trx_id >( trx_id ) )
    if( index.find_at_revision( known->get_id(), fork_point_num ) != nullptr )
      return true;
  // expired since
  return index.find_removed_since_revision( fork_point_num,
    [&]( const transaction_object& trx ) { return trx.trx_id == trx_id; } ) != nullptr;
}

/**
 * Whether the transaction @p trx can be applied in the block @p item of the branch @p below tells (up to its parent),
 * as database::validate_transaction() has it: not expired at the time of the parent, the head while the block is
 * applied, within the expiration window then, its TaPoS block one of the branch or of our chain at or below the fork
 * point, and not applied before on the branch or on our chain up to the fork point. Its operations are not checked
 */
bool can_be_applied( const database& db, const full_transaction_type& trx, const item_ptr& item, const branch_block& below )
{
  const item_ptr parent = item->prev.lock();
  if( !parent )
    return false;
  const protocol::signed_transaction& transaction = trx.get_transaction();
  const fc::time_point_sec now = parent->get_block_header().timestamp;
  const uint32_t window = db.has_hardfork( HIVE_HARDFORK_1_28_EXPIRATION_TIME ) ? HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION :
                                                                                HIVE_MAX_TIME_UNTIL_EXPIRATION;
  if( transaction.expiration > now + window )
    return false;
  if( db.has_hardfork( HIVE_HARDFORK_0_9 ) ? now >= transaction.expiration : now > transaction.expiration )
    return false;

  // the block summary of ref_block_num holds the last block of that number modulo 2^16 at or below the parent
  const uint32_t parent_num = parent->get_block_num();
  const uint32_t ref_num = parent_num - ( ( parent_num - transaction.ref_block_num ) & 0xffff );
  block_id_type ref_id;
  if( ref_num > below.fork_point_num && ref_num <= parent_num )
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
      block_summary_object::id_type( transaction.ref_block_num ), below.fork_point_num );
    if( summary == nullptr )
      return false;
    ref_id = summary->block_id;
  }
  if( transaction.ref_block_prefix != ref_id._hash[ 1 ] )
    return false;

  const protocol::transaction_id_type& trx_id = trx.get_transaction_id();
  return below.transactions->count( trx_id ) == 0 && !is_known_at( db, trx_id, below.fork_point_num );
}

/// Whether a change of an authority of @p account, or of one of the accounts in its owner or active authority at the
/// fork point, may have been made on the branch, so that a transaction it signs can't be told valid
bool is_authority_changed( const std::set< account_name_type >& changed, const authority_getter_at_revision& authorities,
                           const account_name_type& account )
{
  if( changed.count( account ) )
    return true;
  for( const std::optional< protocol::authority >& auth : { authorities.get_owner( account ), authorities.get_active( account ) } )
    if( auth )
      for( const auto& [ name, weight ] : auth->account_auths )
        if( changed.count( name ) )
          return true;
  return false;
}

/// The summary of the branch @p below up to the block @p item built on it
std::shared_ptr< const branch_block > summarize_block( const database& db, const item_ptr& item, const branch_block& below,
                                                        const authority_getter_at_revision& authorities )
{
  auto summary = std::make_shared< branch_block >( below );
  summary->signed_with_key_in_force = false;
  try
  {
    const std::optional< branch_key > in_force = key_on_branch( db, *below.keys, item->get_block_header().witness,
                                                                below.fork_point_num );
    summary->signed_with_key_in_force = in_force && in_force->followed && in_force->key == item->full_block->get_signing_key();
  }
  catch( const fc::exception& )
  {
    // no key is recovered from its signature
  }
  std::shared_ptr< branch_keys > keys;
  std::shared_ptr< std::set< account_name_type > > updated;
  std::shared_ptr< std::set< protocol::transaction_id_type > > transactions;
  std::shared_ptr< std::set< account_name_type > > changed;
  // copied on the first change the block makes, so the summary below keeps its own
  const auto set_key = [&]( const account_name_type& witness, const branch_key& key )
  {
    if( !keys )
    {
      keys = std::make_shared< branch_keys >( *below.keys );
      summary->keys = keys;
    }
    keys->insert_or_assign( witness, key );
  };

  for( const auto& trx : item->full_block->get_full_transactions() )
  {
    const auto& operations = trx->get_transaction().operations;
    if( std::none_of( operations.begin(), operations.end(), changes_key_or_authority ) )
      continue;
    // the transactions before it in the block count as of the branch below it
    if( !can_be_applied( db, *trx, item, *summary ) )
      continue;
    if( !transactions )
    {
      transactions = std::make_shared< std::set< protocol::transaction_id_type > >( *below.transactions );
      summary->transactions = transactions;
    }
    transactions->insert( trx->get_transaction_id() );

    for( const protocol::operation& op : operations )
    {
      if( op.which() == protocol::operation::tag< protocol::witness_update_operation >::value )
      {
        const auto& update = op.get< protocol::witness_update_operation >();
        if( !updated )
        {
          updated = std::make_shared< std::set< account_name_type > >( *below.updated_witnesses );
          summary->updated_witnesses = updated;
        }
        updated->insert( update.owner );
        if( is_authorized_by_active( db, authorities, *trx, update.owner ) )
          set_key( update.owner, branch_key{ update.block_signing_key, true } );
        else if( is_authority_changed( *summary->changed_authorities, authorities, update.owner ) )
          set_key( update.owner, branch_key{ public_key_type(), false } );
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
          const std::optional< branch_key > in_force = key_on_branch( db, *summary->keys, set_properties.owner,
                                                                      below.fork_point_num );
          // as witness_set_properties_evaluator has it: 'key' is the witness's signing key then, and signed it
          if( !in_force || !in_force->followed || in_force->key != key || !is_signed_with( *trx, key ) )
            continue;
          set_key( set_properties.owner, branch_key{ new_key, true } );
        }
        catch( const fc::exception& )
        {
          // a property that doesn't unpack sets nothing
        }
      }
      else
      {
        std::set< account_name_type > accounts;
        add_accounts_given_authorities( op, accounts );
        if( accounts.empty() )
          continue;
        if( !changed )
        {
          changed = std::make_shared< std::set< account_name_type > >( *below.changed_authorities );
          summary->changed_authorities = changed;
        }
        changed->insert( accounts.begin(), accounts.end() );
      }
    }
  }
  return summary;
}

fork_block_check_result check_signing_key( const database& db, const full_block_type& block,
                                           const public_key_type& signing_key, const branch_block& branch )
{
  const account_name_type witness_name = block.get_block_header().witness;
  const std::optional< branch_key > in_force = key_on_branch( db, *branch.keys, witness_name, branch.fork_point_num );
  if( in_force && in_force->followed && in_force->key == signing_key )
    return {};
  if( in_force && !in_force->followed )
    return outcome( verdict::unchecked, "the signing key of witness " + std::string( witness_name ) + " was changed on "
                                        "the branch with an authority that may have changed on the branch" );
  return outcome( verdict::unchecked, "it is not signed with the key witness " + std::string( witness_name ) +
                                      " has on the branch" );
}

/// The current schedule at the fork point @p fork_point_num, or with @p future the future one, none if it was empty or
/// not there then
const witness_schedule_object* schedule_at_fork_point( const database& db, bool future, uint32_t fork_point_num )
{
  // since the hardfork each reshuffle makes the future schedule the current one; the hardfork created it, so it is
  // kept for the fork point if the hardfork was in force there
  if( future && !db.has_hardfork( HIVE_HARDFORK_1_26_FUTURE_WITNESS_SCHEDULE ) )
    return nullptr;
  const witness_schedule_object& now = future ? db.get_future_witness_schedule_object() : db.get_witness_schedule_object();
  const witness_schedule_object* schedule = db.get_index< witness_schedule_index >().find_at_revision( now.get_id(), fork_point_num );
  return schedule != nullptr && schedule->num_scheduled_witnesses != 0 ? schedule : nullptr;
}

/// The first block number past the exactly checked schedule groups of a branch leaving our chain at @p fork_point_num
uint32_t first_unscheduled_block_num( const database& db, uint32_t fork_point_num )
{
  // the schedule is shuffled after the blocks whose number is a multiple of HIVE_MAX_WITNESSES: that block is the last
  // one of the old schedule
  const uint32_t first_reshuffle = ( fork_point_num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
  return first_reshuffle + 1 +
         ( schedule_at_fork_point( db, true, fork_point_num ) != nullptr ? HIVE_MAX_WITNESSES : 0 );
}

/**
 * The exact schedule check of @p block (see fork_block_checker::check()), in the first two schedule groups after the
 * fork point: passed or violates; unswitchable without a schedule at the fork point.  Passed past those groups
 */
fork_block_check_result check_schedule( const database& db, const full_block_type& block, uint32_t fork_point_num )
{
  const witness_schedule_object* current = schedule_at_fork_point( db, false, fork_point_num );
  if( current == nullptr )
    return outcome( verdict::unswitchable, "no witness schedule is kept for #" + std::to_string( fork_point_num ) );
  const witness_schedule_object* future = schedule_at_fork_point( db, true, fork_point_num );
  const account_name_type witness_name = block.get_block_header().witness;
  const uint32_t block_num = block.get_block_num();
  const int64_t slot = absolute_slot( db, block.get_block_header().timestamp );
  if( slot < 0 )
    return outcome( verdict::violates, "its time is before the first block" );

  const uint32_t first_reshuffle = ( fork_point_num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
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

} // namespace

bool fork_block_checker::is_current( const database& db, const branch_block& summary ) const
{
  return is_on_our_chain( db, summary.fork_point_id, summary.fork_point_num ) &&
         !is_on_our_chain( db, summary.lowest_block_id, summary.fork_point_num + 1 );
}

void fork_block_checker::forget_old_summaries( uint32_t last_irreversible_block_num )
{
  if( _summaries.size() <= FORK_BLOCK_CHECK_CACHED_BLOCKS )
    return;
  for( auto itr = _summaries.begin(); itr != _summaries.end(); )
    itr = protocol::block_header::num_from_id( itr->first ) <= last_irreversible_block_num ? _summaries.erase( itr ) : std::next( itr );
  if( _summaries.size() > FORK_BLOCK_CHECK_CACHED_BLOCKS )
    _summaries.clear();
}

std::shared_ptr< const branch_block > fork_block_checker::summarize_branch( const database& db, const item_ptr& parent,
                                                                           bool with_transactions )
{
  // down to a block of our chain, or one whose summary still tells its branch
  std::vector< item_ptr > unsummarized;
  std::shared_ptr< const branch_block > below;
  item_ptr item = parent;
  while( item && !is_on_our_chain( db, item->get_block_id(), item->get_block_num() ) )
  {
    const auto cached = _summaries.find( item->get_block_id() );
    if( cached != _summaries.end() && is_current( db, *cached->second ) )
    {
      below = cached->second;
      break;
    }
    unsummarized.push_back( item );
    item = item->prev.lock();
  }
  if( !below )
  {
    auto fork_point = std::make_shared< branch_block >();
    if( !unsummarized.empty() )
      fork_point->lowest_block_id = unsummarized.back()->get_block_id();
    if( !item )
      return fork_point;
    fork_point->fork_point_id = item->get_block_id();
    fork_point->fork_point_num = item->get_block_num();
    below = std::move( fork_point );
  }
  if( unsummarized.empty() || !with_transactions )
    return below;

  const authority_getter_at_revision authorities( db, below->fork_point_num );
  for( auto itr = unsummarized.rbegin(); itr != unsummarized.rend(); ++itr )
  {
    below = summarize_block( db, *itr, *below, authorities );
    _summaries.insert_or_assign( ( *itr )->get_block_id(), below );
  }
  return below;
}

const std::set< account_name_type >& fork_block_checker::top_voted_at( const database& db, const block_id_type& fork_point_id,
                                                                       uint32_t fork_point_num )
{
  if( fork_point_id == _top_voted_fork_point )
    return _top_voted;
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
  _top_voted.clear();
  for( const auto& [ votes, owner, disabled ] : witnesses )
  {
    if( _top_voted.size() == FORK_BLOCK_TOP_VOTED_WITNESSES )
      break;
    if( !disabled )
      _top_voted.insert( owner );
  }
  _top_voted_fork_point = fork_point_id;
  return _top_voted;
}

fork_block_check_result fork_block_checker::check_group( const database& db, const full_block_type& block,
  const item_ptr& parent, const branch_block& fork_point, bool signed_with_key_in_force )
{
  const uint32_t block_num = block.get_block_num();
  const uint32_t first_unscheduled = first_unscheduled_block_num( db, fork_point.fork_point_num );
  if( block_num < first_unscheduled )
    return {};
  const witness_schedule_object* last_schedule = schedule_at_fork_point( db, true, fork_point.fork_point_num );
  if( last_schedule == nullptr )
    last_schedule = schedule_at_fork_point( db, false, fork_point.fork_point_num );
  const uint32_t positions = last_schedule->num_scheduled_witnesses;
  const std::set< account_name_type >& top_voted = top_voted_at( db, fork_point.fork_point_id, fork_point.fork_point_num );
  const account_name_type witness_name = block.get_block_header().witness;
  const int64_t slot = absolute_slot( db, block.get_block_header().timestamp );
  const uint32_t group_start = ( ( block_num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES;

  // blocks of a group: of top voted witnesses signed with their keys on the branch, and of other witnesses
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
  const auto is_keyed = [&]( const item_ptr& item )
  {
    const auto summary = _summaries.find( item->get_block_id() );
    return summary != _summaries.end() && summary->second->signed_with_key_in_force;
  };

  // one schedule is in force for the blocks of its group, all of them above the fork point; it has as many witnesses
  // as the last one known at the fork point
  block_count group;
  group.add( top_voted.count( witness_name ) != 0, signed_with_key_in_force );
  item_ptr item = parent;
  for( ; item && item->get_block_num() > group_start; item = item->prev.lock() )
  {
    const account_name_type other_name = item->get_block_header().witness;
    const int64_t other_slot = absolute_slot( db, item->get_block_header().timestamp );
    const bool same_position = other_slot >= 0 && other_slot % positions == slot % positions;
    if( same_position != ( other_name == witness_name ) )
      return outcome( verdict::unchecked, same_position ?
        "its slot is at the position of witness " + std::string( other_name ) + " in the schedule of block #" +
          std::to_string( item->get_block_num() ) :
        "witness " + std::string( witness_name ) + " has another position in the schedule of block #" +
          std::to_string( item->get_block_num() ) );
    group.add( top_voted.count( other_name ) != 0, is_keyed( item ) );
  }
  if( group.carried_by_top_voted() )
    return {};
  // the blocks of a group come in the order of its shuffled schedule, so the first ones may all be of other witnesses:
  // the group before, complete, carries it then.  Not one of the exactly checked groups, whose witnesses the
  // schedule at the fork point names
  block_count previous;
  if( group_start >= first_unscheduled )
    for( ; item && item->get_block_num() > group_start - HIVE_MAX_WITNESSES; item = item->prev.lock() )
      previous.add( top_voted.count( item->get_block_header().witness ) != 0, is_keyed( item ) );
  if( group_start >= first_unscheduled && previous.carried_by_top_voted() )
    return {};
  return outcome( verdict::unchecked, "its schedule group has " + std::to_string( group.of_others ) + " blocks of "
    "witnesses outside the " + std::to_string( FORK_BLOCK_TOP_VOTED_WITNESSES ) + " with the most votes, and " +
    std::to_string( group.of_top_voted ) + " of them signed with their keys" +
    ( group_start >= first_unscheduled ? ", as the group before had " + std::to_string( previous.of_others ) + " and " +
                                         std::to_string( previous.of_top_voted ) : std::string() ) );
}

fork_block_check_result fork_block_checker::check( const database& db, const full_block_type& block,
                                                   const item_ptr& parent, const item_ptr& state_head,
                                                   const std::vector< item_ptr >& stored_at_height )
{
  if( !state_head )
    return outcome( verdict::unchecked, "the head of the state is not stored, so there is nothing to check it against" );
  forget_old_summaries( db.get_last_irreversible_block_num() );

  // the fork point first, without reading the branch's transactions
  std::shared_ptr< const branch_block > branch = summarize_branch( db, parent, false );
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
      !db.get_index< transaction_index >().reaches_back_to( fork_point_num ) )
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

  // the exact schedule before the transactions of the branch are read
  const fork_block_check_result schedule = check_schedule( db, block, fork_point_num );
  if( schedule.result != verdict::passed )
    return schedule;

  const block_id_type fork_point_id = branch->fork_point_id;
  branch = summarize_branch( db, parent, true );
  const account_name_type witness_name = block.get_block_header().witness;
  if( witness_at( db, witness_name, fork_point_num ) == nullptr && branch->updated_witnesses->count( witness_name ) == 0 )
    return outcome( verdict::violates, "witness " + std::string( witness_name ) + " is no witness at #" +
                                       std::to_string( fork_point_num ) + ", nor made one on the branch" );
  const fork_block_check_result key = check_signing_key( db, block, signing_key, *branch );
  branch_block fork_point;
  fork_point.fork_point_id = fork_point_id;
  fork_point.fork_point_num = fork_point_num;
  const fork_block_check_result group = check_group( db, block, parent, fork_point, key.result == verdict::passed );
  if( group.result != verdict::passed )
    return group;
  if( key.result != verdict::passed )
    return key;
  return check_blocks_at_height( db, block, stored_at_height );
}

} } // hive::chain
