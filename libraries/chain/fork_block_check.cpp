#include <hive/chain/fork_block_check.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/database_authority_getter.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/full_transaction.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>

#include <hive/protocol/transaction_util.hpp>

#include <chainbase/chainbase.inl>

#include <algorithm>
#include <set>

namespace hive { namespace chain {

namespace {

using verdict = fork_block_check_result::verdict;

fork_block_check_result refusal( verdict result, std::string reason )
{
  fork_block_check_result refused;
  refused.result = result;
  refused.reason = std::move( reason );
  return refused;
}

/// The stored blocks from @p parent down to the block of the chain of @p state_head it builds on, and that block
struct branch_to_fork_point
{
  /// @p parent first; empty if the parent is a block of the chain of @p state_head. None of them is a block of that chain
  std::vector< item_ptr > blocks;
  item_ptr fork_point; ///< none if the branch can't be followed down to the chain: blocks are those it reached then
};

/// The branch of @p parent, by parent links only
branch_to_fork_point walk_to_fork_point( item_ptr parent, item_ptr state_head )
{
  branch_to_fork_point branch;
  while( parent && state_head && parent->get_block_num() > state_head->get_block_num() )
  {
    branch.blocks.push_back( parent );
    parent = parent->prev.lock();
  }
  while( parent && state_head && state_head->get_block_num() > parent->get_block_num() )
    state_head = state_head->prev.lock();
  while( parent && state_head && parent->get_block_id() != state_head->get_block_id() )
  {
    branch.blocks.push_back( parent );
    parent = parent->prev.lock();
    state_head = state_head->prev.lock();
  }
  if( parent && state_head )
    branch.fork_point = parent;
  return branch;
}

/// The absolute slot of a block at @p timestamp (dynamic_global_property_object::current_aslot): the slots since the
/// first block, the same offset from the slots of the time on every chain
int64_t absolute_slot( const database& db, fc::time_point_sec timestamp )
{
  const int64_t offset = int64_t( db.get_dynamic_global_properties().get_current_aslot() ) -
                         int64_t( db.head_block_time().sec_since_epoch() / HIVE_BLOCK_INTERVAL );
  return int64_t( timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL ) + offset;
}

/// Whether the transaction @p trx is signed so that the active authority of @p account in the state of @p db is met
bool is_authorized_by_active( const database& db, const full_transaction_type& trx, const account_name_type& account )
{
  try
  {
    protocol::required_authorities_type required;
    required.required_active.insert( account );
    const database_authority_getter getters( db );
    // the transaction's other operations may need other signatures
    return protocol::has_authorization( db.has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ), true,
                                        required, trx.get_signature_keys(), getters );
  }
  catch( const fc::exception& )
  {
    return false; // no key can be recovered from a signature, or the account is not in the state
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

/**
 * Adds to @p keys the keys the operations of the block @p item set for @p witness: one of a witness_update_operation
 * whose transaction meets the active authority of the witness account, a new_signing_key of a
 * witness_set_properties_operation whose 'key' is one of @p keys and signed the transaction
 */
void add_keys_set_in_block( const database& db, const item_ptr& item, const account_name_type& witness,
                            std::set< public_key_type >& keys )
{
  for( const auto& trx : item->full_block->get_full_transactions() )
    for( const auto& op : trx->get_transaction().operations )
    {
      if( op.which() == protocol::operation::tag< protocol::witness_update_operation >::value )
      {
        const auto& update = op.get< protocol::witness_update_operation >();
        if( update.owner == witness && is_authorized_by_active( db, *trx, witness ) )
          keys.insert( update.block_signing_key );
      }
      else if( op.which() == protocol::operation::tag< protocol::witness_set_properties_operation >::value )
      {
        const auto& set_properties = op.get< protocol::witness_set_properties_operation >();
        if( set_properties.owner != witness )
          continue;
        const auto key_itr = set_properties.props.find( "key" );
        const auto new_key_itr = set_properties.props.find( "new_signing_key" );
        if( key_itr == set_properties.props.end() || new_key_itr == set_properties.props.end() )
          continue;
        try
        {
          public_key_type key;
          fc::raw::unpack_from_vector( key_itr->second, key );
          if( keys.count( key ) == 0 || !is_signed_with( *trx, key ) )
            continue;
          public_key_type new_key;
          fc::raw::unpack_from_vector( new_key_itr->second, new_key );
          keys.insert( new_key );
        }
        catch( const fc::exception& )
        {
          // a property that doesn't unpack sets nothing
        }
      }
    }
}

fork_block_check_result check_signing_key( const database& db, const full_block_type& block,
                                           const branch_to_fork_point& branch, uint32_t fork_point_num )
{
  const account_name_type witness_name = block.get_block_header().witness;
  public_key_type signing_key;
  try
  {
    signing_key = block.get_signing_key();
  }
  catch( const fc::exception& )
  {
    return refusal( verdict::violates, "no key can be recovered from its producer signature" );
  }

  std::set< public_key_type > keys;
  if( const witness_object* witness = db.find_witness( witness_name ) )
    if( const witness_object* at_fork_point = db.get_index< witness_index >().find_at_revision( witness->get_id(), fork_point_num ) )
    {
      if( at_fork_point->signing_key == signing_key )
        return {};
      keys.insert( at_fork_point->signing_key );
    }
  // only on a mismatch: the keys set on the branch, the lowest block first, each counting from the next block on
  for( auto itr = branch.blocks.rbegin(); itr != branch.blocks.rend(); ++itr )
    add_keys_set_in_block( db, *itr, witness_name, keys );
  if( keys.count( signing_key ) != 0 )
    return {};
  return refusal( verdict::violates, "it is not signed with a key witness " + std::string( witness_name ) +
                                     " had at #" + std::to_string( fork_point_num ) + " or was given on the branch" );
}

/// The witnesses taken as those a later schedule of the branch may name (see FORK_BLOCK_TOP_VOTED_WITNESSES)
std::set< account_name_type > top_voted_witnesses( const database& db )
{
  std::set< account_name_type > result;
  uint32_t enabled = 0;
  const auto& by_votes = db.get_index< witness_index, by_vote_name >();
  for( auto itr = by_votes.begin(); itr != by_votes.end() && enabled < FORK_BLOCK_TOP_VOTED_WITNESSES; ++itr )
  {
    result.insert( itr->owner );
    if( !itr->is_disabled() )
      ++enabled;
  }
  return result;
}

fork_block_check_result check_schedule( const database& db, const full_block_type& block,
                                        const branch_to_fork_point& branch, uint32_t fork_point_num )
{
  const witness_schedule_object* schedule = db.get_index< witness_schedule_index >().find_at_revision(
    db.get_witness_schedule_object().get_id(), fork_point_num );
  if( schedule == nullptr || schedule->num_scheduled_witnesses == 0 )
    return refusal( verdict::unswitchable, "no witness schedule is kept for #" + std::to_string( fork_point_num ) );
  const uint32_t schedule_size = schedule->num_scheduled_witnesses;
  const account_name_type witness_name = block.get_block_header().witness;
  const uint32_t block_num = block.get_block_num();
  const int64_t slot = absolute_slot( db, block.get_block_header().timestamp );
  if( slot < 0 )
    return refusal( verdict::violates, "its time is before the first block" );

  // the schedule is shuffled after the blocks whose number is a multiple of HIVE_MAX_WITNESSES
  const uint32_t first_reshuffle = ( fork_point_num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
  if( block_num <= first_reshuffle )
  {
    const account_name_type& scheduled = schedule->current_shuffled_witnesses[ slot % schedule_size ];
    if( scheduled == witness_name )
      return {};
    return refusal( verdict::violates, "its slot is one of witness " + std::string( scheduled ) + ", not of " +
                                       std::string( witness_name ) );
  }

  // the blocks of its schedule group, all of them above the fork point
  const uint32_t group_start = ( ( block_num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES;
  std::set< account_name_type > others_in_group;
  const std::set< account_name_type > top_voted = top_voted_witnesses( db );
  if( top_voted.count( witness_name ) == 0 )
    others_in_group.insert( witness_name );
  for( const item_ptr& item : branch.blocks )
  {
    if( item->get_block_num() <= group_start )
      break;
    const account_name_type other_name = item->get_block_header().witness;
    if( schedule_size == HIVE_MAX_WITNESSES )
    {
      const int64_t other_slot = absolute_slot( db, item->get_block_header().timestamp );
      const bool same_position = other_slot >= 0 && other_slot % HIVE_MAX_WITNESSES == slot % HIVE_MAX_WITNESSES;
      if( same_position != ( other_name == witness_name ) )
        return refusal( verdict::violates, same_position ?
          "its slot is at the position of witness " + std::string( other_name ) + " in the schedule of block #" +
            std::to_string( item->get_block_num() ) :
          "witness " + std::string( witness_name ) + " has another position in the schedule of block #" +
            std::to_string( item->get_block_num() ) );
    }
    if( top_voted.count( other_name ) == 0 )
      others_in_group.insert( other_name );
  }
  if( others_in_group.size() > 1 )
    return refusal( verdict::violates, "its schedule group names " + std::to_string( others_in_group.size() ) +
      " witnesses outside the " + std::to_string( FORK_BLOCK_TOP_VOTED_WITNESSES ) + " with the most votes" );
  return {};
}

} // namespace

fork_block_check_result check_fork_block( const database& db, const full_block_type& block, const item_ptr& parent,
                                          const item_ptr& state_head )
{
  const branch_to_fork_point branch = walk_to_fork_point( parent, state_head );
  const auto unswitchable = [&]( std::string reason )
  {
    fork_block_check_result result = refusal( verdict::unswitchable, std::move( reason ) );
    if( !branch.blocks.empty() )
      result.lowest_branch_block = branch.blocks.back()->get_block_id();
    return result;
  };
  if( !branch.fork_point )
    return unswitchable( "its branch leaves our chain below the blocks kept" );
  const uint32_t fork_point_num = branch.fork_point->get_block_num();
  if( fork_point_num < db.get_last_irreversible_block_num() )
    return unswitchable( "its branch leaves our chain at #" + std::to_string( fork_point_num ) +
                         ", below the last irreversible block" );
  if( !db.get_index< witness_index >().reaches_back_to( fork_point_num ) ||
      !db.get_index< witness_schedule_index >().reaches_back_to( fork_point_num ) )
    return unswitchable( "the state at #" + std::to_string( fork_point_num ) + ", where its branch leaves our chain, is not kept" );

  // as database::validate_block_header() has it: a slot after the parent's
  if( block.get_block_header().timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL <=
      parent->get_block_header().timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL )
    return refusal( verdict::violates, "its slot is not after its parent's" );
  if( block.get_block_header().witness.size() > HIVE_MAX_ACCOUNT_NAME_LENGTH )
    return refusal( verdict::violates, "its producer name is longer than any account name" );

  fork_block_check_result result = check_signing_key( db, block, branch, fork_point_num );
  if( result.result == verdict::passed )
    result = check_schedule( db, block, branch, fork_point_num );
  return result;
}

} } // hive::chain
