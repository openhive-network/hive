#include <hive/chain/hive_fwd.hpp>

#include <appbase/application.hpp>

#include <hive/protocol/transaction_util.hpp>
#include <hive/protocol/hbd_interest.hpp>

#include <hive/chain/external_storage/comments_handler.hpp>
#include <hive/chain/external_storage/comment_lookup_path.hpp>
#include <hive/chain/external_storage/fd_budget.hpp>
#include <hive/chain/notifications.hpp>

#include <hive/chain/detail/state/account_object_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/state_stamp_data_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects.hpp>
#include <hive/chain/detail/state/hardfork_property_object.hpp>
#include <hive/chain/block_write_interface.hpp>
#include <hive/chain/compound.hpp>
#include <hive/chain/database.hpp>
#include <hive/chain/database_authority_getter.hpp>
#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/db_with.hpp>
#include <hive/chain/irreversible_block_data.hpp>
#include <hive/chain/detail/state/dhf_objects.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/shared_db_merkle.hpp>
#include <hive/chain/witness_schedule.hpp>

#include "database_impl.hpp"
#include "database_vesting_helpers.hpp"
#include <hive/chain/database_virtual_operations.hpp>

#include <hive/chain/util/asset.hpp>
#include <hive/chain/util/reward.hpp>
#include <hive/chain/util/uint256.hpp>
#include <hive/chain/util/manabar.hpp>
#include <hive/chain/util/rd_setup.hpp>
#include <hive/chain/util/dhf_processor.hpp>
#include <hive/chain/util/delayed_voting.hpp>
#include <hive/chain/util/decoded_types_data_storage.hpp>
#include <hive/chain/util/impacted.hpp>

#include <hive/chain/rc/rc_objects.hpp>
#include <hive/chain/rc/rc_objects_multiindex.hpp>

#include <fc/uint128.hpp>

#include <fc/container/deque.hpp>

#include <fc/io/fstream.hpp>

#include <boost/scope_exit.hpp>

#include <iostream>

#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <optional>
#include <stdlib.h>

long next_hf_time()
{
  // current "next hardfork" is HF28
  long hfTime =

#ifdef IS_TEST_NET
    1675818000; // Wednesday, February 8, 2023 1:00:00 AM
#else
    1763557200; // Wed Nov 19 2025 13:00:00 GMT+0000
#endif /// IS_TEST_NET

  const char* value = getenv("HIVE_HF28_TIME");
  if (value)
  {
    hfTime = atol(value);
    ilog("HIVE_HF28_TIME has been specified through environment variable as ${value}, long value: ${hfTime}", (value)(hfTime));
  }

  return hfTime;
}

namespace hive { namespace chain {

struct object_schema_repr
{
  std::pair< uint16_t, uint16_t > space_type;
  std::string type;
};

struct operation_schema_repr
{
  std::string id;
  std::string type;
};

struct db_schema
{
  std::map< std::string, std::string > types;
  std::vector< object_schema_repr > object_types;
  std::string operation_type;
  std::vector< operation_schema_repr > custom_operation_types;
};

} }

FC_REFLECT( hive::chain::object_schema_repr, (space_type)(type) )
FC_REFLECT( hive::chain::operation_schema_repr, (id)(type) )
FC_REFLECT( hive::chain::db_schema, (types)(object_types)(operation_type)(custom_operation_types) )

namespace hive { namespace chain {

database_impl::database_impl( database& self ) : _self(self), _evaluator_registry(self), _rc(self) {}

void database_impl::register_new_type(util::abstract_type_registrar& r)
{
  r.register_type(*_decoded_types_data_storage);
}

void database_impl::delete_decoded_types_data_storage()
{
  FC_ASSERT(_decoded_types_data_storage);
  _decoded_types_data_storage.reset();
}

database::database( appbase::application& app )
  : _my( new database_impl(*this) ), theApp( app )
{}

resource_credits& database::rc()
{
  return _my->_rc;
}

const resource_credits& database::rc() const
{
  return _my->_rc;
}

void database::begin_type_register_process(util::abstract_type_registrar& r)
{
  _my->register_new_type(r);
}

database::~database()
{
  clear_pending();
}

void database::pre_open( const open_args& args )
{
  try
  {
    init_schema();
    helpers::environment_extension_resources environment_extension(
                                                theApp.get_version_string(),
                                                theApp.get_plugins_names(),
                                                []( const std::string& message ){ wlog( message.c_str() ); }
                                              );
    ilog("Opening/creating shared memory from ${path}", ("path", args.shared_mem_dir.generic_string()));
    try
    {
      // open() completes the creation: until then, a start finds the state it leaves incomplete and refuses it
      chainbase::database::open( args.shared_mem_dir, args.chainbase_flags | chainbase::database::track_creation,
        args.shared_file_size, args.database_cfg, &environment_extension );
    }
    catch( const chainbase::incomplete_state& e )
    {
      FC_THROW_EXCEPTION( shm_state_definitions_mismatch_exception, "${what}", ( "what", e.what() ) );
    }
    reset_singleton_cache();
    initialize_irreversible_storage();
  }
  catch( const shm_state_definitions_mismatch_exception& )
  {
    // a state this build cannot use is refused by the caller, which reports it once (hived refuses to start)
    throw;
  }
  FC_CAPTURE_LOG_AND_RETHROW( (args.data_dir)(args.shared_mem_dir)(args.shared_file_size) )
}

void database::open( const open_args& args )
{
  try
  {
    FC_ASSERT(get_is_open(), "database::pre_open must be called first!");
    initialize_state_independent_data(args);
    _block_writer->on_state_independent_data_initialized();
    load_state_initial_data(args);
    verify_match_of_blockchain_configuration();
    complete_creation();
  }
  catch( const shm_state_definitions_mismatch_exception& )
  {
    throw; // refused by the caller, as in pre_open
  }
  catch( const blockchain_config_mismatch_exception& )
  {
    throw; // refused by the caller, as in pre_open
  }
  FC_CAPTURE_LOG_AND_RETHROW( (args.data_dir)(args.shared_mem_dir)(args.shared_file_size) )
}

void database::initialize_state_independent_data(const open_args& args)
{
  _my->create_new_decoded_types_data_storage();
  _my->_decoded_types_data_storage->register_new_type<irreversible_block_data_type>();

  try
  {
    initialize_indexes();
    set_may_have_removed_proposals();
    get_comments_handler().open();
  }
  catch( const chainbase::container_layout_mismatch& e )
  {
    // refused like other state laid out by another build, which chain_plugin reports as a refused startup
    FC_THROW_EXCEPTION( shm_state_definitions_mismatch_exception, "${what}", ( "what", e.what() ) );
  }
  catch( const chainbase::index_set_mismatch& e )
  {
    FC_THROW_EXCEPTION( shm_state_definitions_mismatch_exception, "${what}", ( "what", e.what() ) );
  }
  verify_match_of_state_objects_definitions_from_shm();
  initialize_evaluators();

  if(!find< dynamic_global_property_object >())
  {
    with_write_lock([&]()
    {
      init_genesis();
    });
  }

  _benchmark_dumper.set_enabled(args.benchmark_is_enabled);

  _shared_file_full_threshold = args.shared_file_full_threshold;
  _shared_file_scale_rate = args.shared_file_scale_rate;

  /// Initialize all static (state independent) specific to hardforks
  init_hardforks();
}

void database::load_state_initial_data(const open_args& args)
{
  uint32_t hb = head_block_num();
  uint32_t last_irreversible_block = get_last_irreversible_block_num();

  FC_ASSERT(hb >= last_irreversible_block);

  ilog("Loaded a blockchain database holding a state specific to head block: ${hb} and last irreversible block: ${last_irreversible_block}", (hb)(last_irreversible_block));

  // Rewind all undo state. This should return us to the state at the last irreversible block.
  with_write_lock([&]() {
    ilog("Attempting to rewind all undo state...");

    undo_all();

    ilog("Rewind undo state done.");

    uint32_t new_hb = head_block_num();
    notify_switch_fork( new_hb );


    FC_ASSERT(new_hb >= last_irreversible_block);

    FC_ASSERT(get_last_irreversible_block_num() == last_irreversible_block, "Undo operation should not touch irreversible block value");

    ilog("Blockchain state database is AT IRREVERSIBLE state specific to head block: ${hb} and LIB: ${lb}",
         ("hb", head_block_num())("lb", this->get_last_irreversible_block_num()));

    FC_ASSERT(revision() == head_block_num(), "Chainbase revision does not match head block num.",
             ("rev", revision())("head_block", head_block_num()));
    if (args.do_validate_invariants)
      validate_invariants();
  });

  if (head_block_num())
  {
    std::shared_ptr<full_block_type> head_block = 
      _block_writer->get_block_reader().read_block_by_num(head_block_num());
    // This assertion should be caught and a reindex should occur
    FC_ASSERT(head_block && head_block->get_block_id() == head_block_id(),
    "Chain state {\"block-number\": ${block_number1} \"id\":\"${block_hash1}\"} does not match block log {\"block-number\": ${block_number2} \"id\":\"${block_hash2}\"}. Please reindex blockchain.",
    ("block_number1", head_block_num())("block_hash1", head_block_id())("block_number2", head_block ? head_block->get_block_num() : 0)("block_hash2", head_block ? head_block->get_block_id() : block_id_type()));
  }

  with_read_lock([&]() {
    const auto& hardforks = get_hardfork_property_object();
    FC_ASSERT(hardforks.last_hardfork <= HIVE_NUM_HARDFORKS, "Chain knows of more hardforks than configuration", ("hardforks.last_hardfork", hardforks.last_hardfork)("HIVE_NUM_HARDFORKS", HIVE_NUM_HARDFORKS));
    FC_ASSERT(_hardfork_versions.versions[hardforks.last_hardfork] <= HIVE_BLOCKCHAIN_VERSION, "Blockchain version is older than last applied hardfork");
    FC_ASSERT(HIVE_BLOCKCHAIN_HARDFORK_VERSION >= HIVE_BLOCKCHAIN_VERSION);
    FC_ASSERT(HIVE_BLOCKCHAIN_HARDFORK_VERSION == _hardfork_versions.versions[HIVE_NUM_HARDFORKS], "Blockchain version mismatch", (HIVE_BLOCKCHAIN_HARDFORK_VERSION)(_hardfork_versions.versions[HIVE_NUM_HARDFORKS]));
  });

#ifdef USE_ALTERNATE_CHAIN_ID
  /// Leave the chain-id passed to cmdline option.
#else
  with_read_lock([&]() {
    const auto& hardforks = get_hardfork_property_object();
    if(hardforks.last_hardfork >= HIVE_HARDFORK_1_24)
    {
      ilog("Loaded blockchain which had already processed hardfork 24, setting Hive chain id");
      set_chain_id(HIVE_CHAIN_ID);
    }
  });
#endif /// IS_TEST_NET
}

void database::wipe(const fc::path& shared_mem_dir)
{
  if( get_is_open() )
    close();

  get_comments_handler().wipe();

  notify_wipe();

  chainbase::database::wipe( shared_mem_dir );
  reset_singleton_cache();
}

void database::close()
{
  try
  {
    if(get_is_open() == false)
      wlog("database::close method is MISUSED since it is NOT opened atm...");

    ilog( "Closing database" );

    // Since pop_block() will move tx's in the popped blocks into pending,
    // we have to clear_pending() after we're done popping to get a clean
    // DB state (issue #336).
    clear_pending();

    flush_to_all_storages( true );
    get_comments_handler().close();

    auto lib = this->get_last_irreversible_block_num();

    ilog("Database flushed at last irreversible block: ${b}", ("b", lib));

    chainbase::database::close();
    reset_singleton_cache();

    ilog( "Database is closed" );
  }
  FC_CAPTURE_AND_RETHROW()
}

/**
  * Only return true *if* the transaction has not expired or been invalidated. If this
  * method is called with a VERY old transaction we will return false, they should
  * query things by blocks if they are that old.
  */
bool database::is_known_transaction( const transaction_id_type& id, bool ignore_pending )const
{ try {
  const auto& trx_idx = get_index<transaction_index, by_trx_id>();
  bool found = trx_idx.find( id ) != trx_idx.end();
  if( found || ignore_pending )
    return found;
  return _pending_tx_index.find( id ) != _pending_tx_index.end();
} FC_CAPTURE_AND_RETHROW() }

chain_id_type database::get_chain_id() const
{
  return hive_chain_id;
}

chain_id_type database::get_old_chain_id() const
{
#ifdef USE_ALTERNATE_CHAIN_ID
  return hive_chain_id; /// In testnet always use the chain-id passed as hived option
#else
  return OLD_CHAIN_ID;
#endif /// IS_TEST_NET
}

chain_id_type database::get_new_chain_id() const
{
#ifdef USE_ALTERNATE_CHAIN_ID
  return hive_chain_id; /// In testnet always use the chain-id passed as hived option
#else
  return HIVE_CHAIN_ID;
#endif /// IS_TEST_NET
}

void database::set_chain_id( const chain_id_type& chain_id )
{
  hive_chain_id = chain_id;

  idump( (hive_chain_id) );
#ifdef USE_ALTERNATE_CHAIN_ID
  set_chain_id_for_transaction_signature_validation(chain_id);
#endif
}

std::string database::get_treasury_name( uint32_t hardfork ) const
{
  if( hardfork >= HIVE_HARDFORK_1_24_TREASURY_RENAME )
    return NEW_HIVE_TREASURY_ACCOUNT;
  else
    return OBSOLETE_TREASURY_ACCOUNT;
}

bool database::is_treasury( const account_name_type& name )const
{
  return ( name == NEW_HIVE_TREASURY_ACCOUNT ) || ( name == OBSOLETE_TREASURY_ACCOUNT );
}

const account_object& database::get_account( const account_id_type id )const
{ try {
    const auto* _account = find_account( id );
    FC_ASSERT( _account != nullptr && "By id", "Account with id ${acc} doesn't exist", ("acc", id) );
  return *_account;
} FC_CAPTURE_AND_RETHROW( (id) ) }

const account_object* database::find_account( const account_id_type& id )const
{
  return find< account_object, by_id >( id );
}

const account_object& database::get_account( const account_name_type& name )const
{ try {
    const auto* _account = find_account( name );
    FC_ASSERT( _account != nullptr && "By name", "Account ${acc} doesn't exist", ("acc", name) );
    return *_account;
} FC_CAPTURE_AND_RETHROW( (name) ) }

const account_object* database::find_account( const account_name_type& name )const
{
  return find< account_object, by_name_hash >( name );
}

comment database::get_comment( const account_id_type& author, const shared_string& permlink )const
{
  return get_comments_handler().get_comment( author, to_string( permlink ), true /*comment_is_required*/ );
}

comment database::get_comment( const account_name_type& author, const shared_string& permlink )const
{
  const account_object& _account = get_account( author );
  return get_comments_handler().get_comment( _account.get_id(), to_string( permlink ), true /*comment_is_required*/ );
}

comment database::find_comment( const account_id_type& author, const shared_string& permlink )const
{
  return get_comments_handler().get_comment( author, to_string( permlink ), false /*comment_is_required*/ );
}

comment database::find_comment( const account_name_type& author, const shared_string& permlink )const
{
  const account_object* _account = find_account( author );

  if( !_account )
    return comment();

  return get_comments_handler().get_comment( _account->get_id(), to_string( permlink ), false /*comment_is_required*/ );
}

comment database::get_comment( const account_id_type& author, const string& permlink )const
{
  return get_comments_handler().get_comment( author, permlink, true /*comment_is_required*/ );
}

comment database::get_comment( const account_name_type& author, const string& permlink )const
{
  const account_object& _account = get_account( author );
  return get_comments_handler().get_comment( _account.get_id(), permlink, true /*comment_is_required*/ );
}

comment database::find_comment( const account_id_type& author, const string& permlink )const
{
  return get_comments_handler().get_comment( author, permlink, false /*comment_is_required*/ );
}

comment database::find_comment( const account_name_type& author, const string& permlink )const
{
  const account_object* _account = find_account( author );

  if( !_account )
    return comment();

  return get_comments_handler().get_comment( _account->get_id(), permlink, false /*comment_is_required*/ );
}

const dynamic_global_property_object&database::get_dynamic_global_properties() const
{ try {
  return get_singleton( _singletons.dynamic_global_properties, [&]() -> const auto& { return get< dynamic_global_property_object >(); } );
} FC_CAPTURE_AND_RETHROW() }

const state_stamp_data_object& database::get_state_stamp_data() const
{ try {
  return get< state_stamp_data_object >();
} FC_CAPTURE_AND_RETHROW() }

int16_t database::get_remove_threshold() const
{
  return get_dynamic_global_properties().get_current_remove_threshold();
}

void database::set_remove_threshold( int16_t val )
{
  modify( get_dynamic_global_properties(), [&]( dynamic_global_property_object& gpo )
  {
    gpo.set_current_remove_threshold( val );
  } );
}

bool database::may_have_removed_proposals() const
{
  // undo can restore proposals marked `removed` that were already swept
  return !_no_removed_proposals_at_undo_count ||
    *_no_removed_proposals_at_undo_count != get_undo_change_count< proposal_index >();
}

void database::set_may_have_removed_proposals()
{
  _no_removed_proposals_at_undo_count.reset();
}

void database::set_no_removed_proposals()
{
  _no_removed_proposals_at_undo_count = get_undo_change_count< proposal_index >();
}

uint32_t database::get_node_skip_flags() const
{
  return _node_property_object.skip_flags;
}

void database::set_node_skip_flags( uint32_t skip_flags )
{
  _node_property_object.skip_flags = skip_flags;
}

const feed_history_object& database::get_feed_history()const
{ try {
  return get_singleton( _singletons.feed_history, [&]() -> const auto& { return get< feed_history_object >(); } );
} FC_CAPTURE_AND_RETHROW() }

const HBD_price& database::get_hbd_price()const
{
  return get_feed_history().current_median_history;
}

const time_point_sec database::calculate_discussion_payout_time( const comment_object& comment )const
{
  const comment_object& _comment = get_comment_for_payout_time( comment );

  const comment_cashout_object* comment_cashout = find_comment_cashout( _comment );
  if( comment_cashout )
    return comment_cashout->get_cashout_time();
  else
    return time_point_sec::maximum();
}

const time_point_sec database::calculate_discussion_payout_time( const comment_object& comment, const comment_cashout_object& comment_cashout )const
{
  const comment_object& _comment = get_comment_for_payout_time( comment );

  if( _comment.get_id() == comment.get_id() )
  {
    return comment_cashout.get_cashout_time();
  }
  else
  {
    const comment_cashout_object* _comment_cashout = find_comment_cashout( _comment );
    if( _comment_cashout )
      return _comment_cashout->get_cashout_time();
    else
      return time_point_sec::maximum();
  }
}

const reward_fund_object& database::get_reward_fund() const
{
  return get_singleton( _singletons.reward_fund,
    [&]() -> const auto& { return get< reward_fund_object, by_name >( HIVE_POST_REWARD_FUND_NAME ); } );
}

const rc_resource_param_object& database::get_rc_resource_params() const
{
  return get_singleton( _singletons.rc_resource_params,
    [&]() -> const auto& { return get< rc_resource_param_object, by_id >( rc_resource_param_id_type() ); } );
}

const rc_pool_object& database::get_rc_pool() const
{
  return get_singleton( _singletons.rc_pool, [&]() -> const auto& { return get< rc_pool_object, by_id >( rc_pool_id_type() ); } );
}

const rc_stats_object& database::get_rc_pending_stats() const
{
  return get_singleton( _singletons.rc_pending_stats, [&]() -> const auto& { return get< rc_stats_object >( RC_PENDING_STATS_ID ); } );
}

const rc_stats_object& database::get_rc_archive_stats() const
{
  return get_singleton( _singletons.rc_archive_stats, [&]() -> const auto& { return get< rc_stats_object >( RC_ARCHIVE_STATS_ID ); } );
}

void database::reset_singleton_cache()
{
  _singletons.dynamic_global_properties.store( nullptr, std::memory_order_relaxed );
  _singletons.hardfork_properties.store( nullptr, std::memory_order_relaxed );
  _singletons.feed_history.store( nullptr, std::memory_order_relaxed );
  _singletons.witness_schedule.store( nullptr, std::memory_order_relaxed );
  _singletons.future_witness_schedule.store( nullptr, std::memory_order_relaxed );
  _singletons.reward_fund.store( nullptr, std::memory_order_relaxed );
  _singletons.rc_resource_params.store( nullptr, std::memory_order_relaxed );
  _singletons.rc_pool.store( nullptr, std::memory_order_relaxed );
  _singletons.rc_pending_stats.store( nullptr, std::memory_order_relaxed );
  _singletons.rc_archive_stats.store( nullptr, std::memory_order_relaxed );
}

void database::on_undo()
{
  reset_singleton_cache();
}

const comment_cashout_object* database::find_comment_cashout( const comment_object& comment ) const
{
  return find_comment_cashout( comment.get_id() );
}

const comment_cashout_ex_object* database::find_comment_cashout_ex( const comment_object& comment ) const
{
  return find_comment_cashout_ex( comment.get_id() );
}


uint32_t database::witness_participation_rate()const
{
  const dynamic_global_property_object& dpo = get_dynamic_global_properties();
  return uint64_t(HIVE_100_PERCENT) * fc::uint128_popcount(dpo.get_recent_slots_filled()) / 128;
}

bool database::is_fast_confirm_transaction(const std::shared_ptr<full_transaction_type>& full_transaction)
{
  const signed_transaction& trx = full_transaction->get_transaction();
  return trx.operations.size() == 1 && trx.operations.front().which() == operation::tag<witness_block_approve_operation>::value;
}

/**
  * Attempts to push the transaction into the pending queue
  *
  * When called to push a locally generated transaction, set the skip_block_size_check bit on the skip argument. This
  * will allow the transaction to be pushed even if it causes the pending block size to exceed the maximum block size.
  * Although the transaction will probably not propagate further now, as the peers are likely to have their pending
  * queues full as well, it will be kept in the queue to be propagated later when a new block flushes out the pending
  * queues.
  */
void database::process_non_fast_confirm_transaction( const std::shared_ptr<full_transaction_type>& full_transaction, uint32_t skip )
{
  // before any key is recovered, and outside the rethrow below, which captures the whole transaction
  require_acceptable_pending_signature_count( *full_transaction );
  const signed_transaction& trx = full_transaction->get_transaction(); // just for the rethrow
  try
  {
    FC_ASSERT( not is_fast_confirm_transaction(full_transaction),
               "Use chain_plugin::push_transaction for transaction ${trx}", (trx) );

    size_t trx_size = full_transaction->get_transaction_size();
    //ABW: why is that limit related to block size and not HIVE_MAX_TRANSACTION_SIZE?
    //DLN: the block size is dynamically voted by witnesses, so this code ensures that the transaction
    //can fit into the currently voted block size.
    auto trx_size_limit = get_dynamic_global_properties().get_maximum_block_size() - 256;
    FC_ASSERT(trx_size <= trx_size_limit, "Transaction too large - size = ${trx_size}, limit ${trx_size_limit}",
              (trx_size)(trx_size_limit));

    detail::with_skip_flags(*this, skip, [&]()
    {
      BOOST_SCOPE_EXIT( this_ ) { this_->clear_tx_status(); } BOOST_SCOPE_EXIT_END
      set_tx_status( TX_STATUS_UNVERIFIED );
      _push_transaction(full_transaction);
    });
  }
  FC_CAPTURE_AND_RETHROW((trx))
}

uint64_t database::relay_limit( uint64_t flood_pending_size, uint16_t flood_relay_percent )
{
  return flood_pending_size * flood_relay_percent / 100;
}

uint64_t database::get_relay_limit() const
{
  return relay_limit( resource_credits::flood_pending_size( get_dynamic_global_properties().get_maximum_block_size() ), _flood_relay_percent );
}

uint64_t database::held_release_pace( uint32_t maximum_block_size, uint16_t held_release_pace_percent )
{
  return uint64_t( maximum_block_size ) * held_release_pace_percent / 100;
}

bool database::is_worth_relaying( const full_transaction_type& full_transaction ) const
{
  // checked whatever pending holds: the RC code marks a transaction privileged (full_transaction_type::check_privilege())
  // only above the flood level, and puts it at the front of pending instead of the back
  if( rc().is_privileged_transaction( full_transaction ) )
    return true;
  // a transaction that is not privileged was put at the back, and counted as relayed until relay_or_hold() holds it;
  // for one larger than what is counted (should the two privilege checks ever differ) the subtraction saturates
  // rather than wrapping, which would keep it from being relayed
  const uint64_t size = full_transaction.get_transaction_size();
  const uint64_t relayed_ahead = _pending_tx_relayed_size > size ? _pending_tx_relayed_size - size : 0;
  return relayed_ahead <= get_relay_limit();
}

bool database::is_witness_updated_by_pending_transactions( const account_name_type& owner ) const
{
  for( const std::shared_ptr<full_transaction_type>& full_transaction : _pending_tx )
    for( const operation& op : full_transaction->get_transaction().operations )
    {
      if( op.which() == operation::tag<witness_update_operation>::value )
      {
        if( op.get<witness_update_operation>().owner == owner )
          return true;
      }
      else if( op.which() == operation::tag<witness_set_properties_operation>::value )
      {
        if( op.get<witness_set_properties_operation>().owner == owner )
          return true;
      }
      // mining, valid only before hardfork 17, sets the signing key of the miner, which takes some decoding to tell
      else if( op.which() == operation::tag<pow_operation>::value || op.which() == operation::tag<pow2_operation>::value )
        return true;
    }
  return false;
}

bool database::relay_or_hold( const std::shared_ptr<full_transaction_type>& full_transaction )
{
  // one _push_transaction() put in front of pending (full_transaction_type::check_privilege()) is relayed as privileged,
  // and is not in _pending_tx_relayed_size to be held out of it
  if( _pending_tx.empty() || _pending_tx.back() != full_transaction )
    return true;
  // while transactions are held, a newer one that is not privileged is held behind them: transactions then go out
  // only as release_held_transactions() releases them, oldest first, and not as soon as the relayed pending drains
  // below the relay limit
  if( _held_tx.empty() ? is_worth_relaying( *full_transaction ) : rc().is_privileged_transaction( *full_transaction ) )
    return true;
  _held_tx.push_back( full_transaction );
  _pending_tx_relayed_size -= full_transaction->get_transaction_size();
  return false;
}

size_t database::release_held_transactions( size_t releasable )
{
  releasable = std::min( releasable, _held_tx.size() );
  if( releasable == 0 )
    return 0;
  const uint64_t relay_limit = get_relay_limit();
  // the pace is per block height, not per reapply: a fork switch or a block that doesn't become head reapplies
  // pending too
  if( head_block_num() > _held_release_block_num )
  {
    _held_release_block_num = head_block_num();
    _held_release_budget = held_release_pace( get_dynamic_global_properties().get_maximum_block_size(), _held_release_pace_percent );
  }
  size_t released = 0;
  std::lock_guard<std::mutex> guard( _transaction_release_mutex );
  for( ; released < releasable && _pending_tx_relayed_size <= relay_limit && _held_release_budget > 0; ++released )
  {
    const size_t size = _held_tx.front()->get_transaction_size();
    _pending_tx_relayed_size += size;
    _held_release_budget -= std::min< uint64_t >( size, _held_release_budget );
    if( _transaction_release )
      _transaction_release( _held_tx.front(), true );
    _held_tx.pop_front();
  }
  return released;
}

void database::report_unreleased_held_transactions( const std::deque<std::shared_ptr<full_transaction_type>>& previously_held )
{
  std::lock_guard<std::mutex> guard( _transaction_release_mutex );
  if( !_transaction_release )
    return;
  auto kept = _held_tx.begin();
  for( const std::shared_ptr<full_transaction_type>& full_transaction : previously_held )
  {
    if( kept != _held_tx.end() && *kept == full_transaction )
      ++kept;
    else
      _transaction_release( full_transaction, false );
  }
}

void database::set_transaction_release_callback( transaction_release_callback release )
{
  std::lock_guard<std::mutex> guard( _transaction_release_mutex );
  _transaction_release = std::move( release );
}

struct custom_op_visitor
{
  typedef void result_type;

  typedef decltype( database::_pending_tx_custom_op_count ) counter_map;
  counter_map& _pending_tx_custom_op_count;
  counter_map& _current_tx_custom_op_count;

  custom_op_visitor( counter_map& multi_tx_counter, counter_map& current_tx_counter )
    : _pending_tx_custom_op_count( multi_tx_counter ), _current_tx_custom_op_count( current_tx_counter ) {}

  template< typename T >
  void operator()( const T& )const {}

  void limit_custom_op_count( const operation& op )const
  {
    flat_set< account_name_type > impacted;
    app::operation_get_impacted_accounts( op, impacted );

    for( const account_name_type& account : impacted )
    {
      auto insert_info = _current_tx_custom_op_count.emplace( account, 0 );
      ++( insert_info.first->second );
      if( insert_info.second ) // just added - copy potentially existing counter from pending
      {
        auto it = _pending_tx_custom_op_count.find( account );
        if( it != _pending_tx_custom_op_count.end() )
          insert_info.first->second += it->second;
      }
      FC_ASSERT( insert_info.first->second <= HIVE_CUSTOM_OP_BLOCK_LIMIT,
        "Account ${a} already submitted ${n} custom json operation(s) this block.",
        ( "a", account )( "n", HIVE_CUSTOM_OP_BLOCK_LIMIT ) );
    }
  }

  void operator()( const custom_operation& o )const { limit_custom_op_count( o ); }
  void operator()( const custom_json_operation& o )const { limit_custom_op_count( o ); }
  void operator()( const custom_binary_operation& o )const { limit_custom_op_count( o ); }
};

void database::_push_transaction(const std::shared_ptr<full_transaction_type>& full_transaction)
{
  const auto& trx_id = full_transaction->get_transaction_id();
  FC_ASSERT( !is_known_transaction( trx_id ), "Duplicate transaction check failed", ( trx_id ) );

  // If this is the first transaction pushed after applying a block, start a new undo session.
  // This allows us to quickly rewind to the clean state of the head block, in case a new block arrives.
  if (!_pending_tx_session.has_value())
    _pending_tx_session.emplace( start_undo_session(), start_undo_session() );

  try
  {
    // check if there is not too many custom operations added with current transaction
    // a copy of the pending map's hasher, since a default constructed one draws a new random key
    decltype( _pending_tx_custom_op_count ) _current_tx_custom_op_count( 0, _pending_tx_custom_op_count.hash_function() );
    custom_op_visitor visitor( _pending_tx_custom_op_count, _current_tx_custom_op_count );
    for( const auto& op : full_transaction->get_transaction().operations )
      op.visit( visitor );

    _apply_transaction(full_transaction);

    // since transaction was accepted, consolidate custom op counters for that transaction with all pending counters
    for( const auto& counter : _current_tx_custom_op_count )
      _pending_tx_custom_op_count[ counter.first ] = counter.second;

    if( full_transaction->check_privilege() && is_validating_one_tx() )
    {
      // reuse mechanism used for forks to make sure privileged transaction gets rewritten to the start
      // of pendling list and therefore won't be delayed indefinitely by the transaction flood
      _popped_tx.emplace_front( full_transaction );
    }
    else
    {
      _pending_tx.push_back( full_transaction );
      _pending_tx_size += full_transaction->get_transaction_size();
      _pending_tx_relayed_size += full_transaction->get_transaction_size();
    }

    _pending_tx_index.emplace( trx_id );
    // The transaction applied successfully. Merge its changes into the pending block session.
    _pending_tx_session->second.squash( true );
  }
  catch( ... )
  {
    _pending_tx_session->second.undo( true );
    throw;
  }
}

/**
  * Removes the most recent block from the database and
  * undoes any changes it made.
  */
void database::pop_block()
{
  try
  {
    try
    {
      _pending_tx_session.reset();
    }
    FC_CAPTURE_AND_RETHROW()

    block_id_type head_id = head_block_id();

    /// save the head block so we can recover its transactions
    std::shared_ptr<full_block_type> full_head_block;
    try
    {
      full_head_block = _block_writer->get_block_reader().fetch_block_by_id(head_id);
    }
    FC_CAPTURE_AND_RETHROW()

    HIVE_ASSERT(full_head_block, pop_empty_chain, "there are no blocks to pop");

    try
    {
      _block_writer->pop_block();
    }
    FC_CAPTURE_AND_RETHROW()
    try
    {
      undo();
    }
    FC_CAPTURE_AND_RETHROW()

    try
    {
      _popped_tx.insert(_popped_tx.begin(), full_head_block->get_full_transactions().begin(), full_head_block->get_full_transactions().end());
    }
    FC_CAPTURE_AND_RETHROW()
  }
  FC_CAPTURE_AND_RETHROW()
}

uint32_t database::pop_block_extended( const block_id_type end_block )
{
  try
  {
    while( head_block_id() != end_block )
    {
      const block_id_type id_being_popped = head_block_id();
      ilog(" - Popping block ${id_being_popped}", (id_being_popped));
      pop_block();
      ilog(" - Popped block ${id_being_popped}", (id_being_popped));
    }

    return head_block_num();
  }
  FC_LOG_AND_RETHROW()
}

void database::clear_pending()
{
  try
  {
    assert( _pending_tx.empty() || _pending_tx_session.has_value() );
    _pending_tx.clear();
    _pending_tx_size = 0;
    _pending_tx_relayed_size = 0;
    {
      std::lock_guard<std::mutex> guard( _transaction_release_mutex );
      if( _transaction_release )
        for( const std::shared_ptr<full_transaction_type>& full_transaction : _held_tx )
          _transaction_release( full_transaction, false );
    }
    _held_tx.clear();
    _pending_tx_session.reset();
    _pending_tx_index.clear();
    _pending_tx_custom_op_count.clear();
  }
  FC_CAPTURE_AND_RETHROW()
}

operation_notification database_impl::create_operation_notification( const operation& op ) const
{
  operation_notification note(op);
  note.trx_id       = _self._current_trx_id;
  note.block        = _self._current_block_num;
  note.timestamp    = _self.get_current_timestamp();
  note.trx_in_block = _self._current_trx_in_block;
  note.op_in_trx    = _self._current_op_in_trx;
  note.virtual_op   = hive::protocol::is_virtual_operation(op);
  return note;
}

void database::fill_operation_notification( operation_notification& note, bool increment_op_counter )
{
  if( increment_op_counter )
    ++_current_op_in_trx;
  note.trx_id       = _current_trx_id;
  note.block        = _current_block_num;
  note.timestamp    = get_current_timestamp();
  note.trx_in_block = _current_trx_in_block;
  note.op_in_trx    = _current_op_in_trx;
}

void push_virtual_operation( database& db, const operation& op )
{
  FC_ASSERT( is_virtual_operation( op ) && "on push" );
  operation_notification note( op );
  note.virtual_op = true;
  db.fill_operation_notification( note, true );
  db.notify_pre_apply_operation( note );
  db.notify_post_apply_operation( note );
}

void pre_push_virtual_operation( database& db, const operation& op )
{
  FC_ASSERT( is_virtual_operation( op ) && "on pre-push" );
  operation_notification note( op );
  note.virtual_op = true;
  db.fill_operation_notification( note, true );
  db.notify_pre_apply_operation( note );
}

void post_push_virtual_operation( database& db, const operation& op, const fc::optional<uint64_t>& op_in_trx )
{
  FC_ASSERT( is_virtual_operation( op ) && "on post-push" );
  operation_notification note( op );
  note.virtual_op = true;
  db.fill_operation_notification( note, false );
  if( op_in_trx.valid() )
    note.op_in_trx = *op_in_trx;
  db.notify_post_apply_operation( note );
}

void push_interpreted_operation( database& db, const operation& op )
{
  FC_ASSERT( !is_virtual_operation( op ) && "on push interpreted" );
  const operation_notification* carrier = db.get_current_applied_operation_info();
  FC_ASSERT( carrier != nullptr && "interpreted operation needs carrier" );
  operation_notification note( op );
  note.trx_id       = carrier->trx_id;
  note.block        = carrier->block;
  note.timestamp    = carrier->timestamp;
  note.trx_in_block = carrier->trx_in_block;
  note.op_in_trx    = carrier->op_in_trx; // not _current_op_in_trx - carrier might have emitted virtual operations
  note.virtual_op   = false;
  db.notify_pre_apply_operation( note );
  db.notify_post_apply_operation( note );
}

void database::notify_pre_apply_operation( const operation_notification& note )
{
  comments_handler::lookup_path_scope lookup_scope( comments_handler::lookup_path::operation_notification );
  HIVE_TRY_NOTIFY( _my->_pre_apply_operation_signal, note )
}

void database::notify_post_apply_operation( const operation_notification& note )
{
  comments_handler::lookup_path_scope lookup_scope( comments_handler::lookup_path::operation_notification );
  HIVE_TRY_NOTIFY( _my->_post_apply_operation_signal, note )
}

void database::notify_pre_apply_block( const block_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_pre_apply_block_signal, note )
}

void database::notify_irreversible_block( uint32_t block_num )
{
  HIVE_TRY_NOTIFY( _my->_on_irreversible_block, block_num )
}

void database::notify_switch_fork( uint32_t block_num )
{
  HIVE_TRY_NOTIFY( _my->_switch_fork_signal, block_num )
}

void database::notify_post_apply_block( const block_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_post_apply_block_signal, note )
}

void database::notify_fail_apply_block( const block_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_fail_apply_block_signal, note )
}

void database::notify_pre_apply_transaction( const transaction_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_pre_apply_transaction_signal, note )
}

void database::notify_post_apply_transaction( const transaction_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_post_apply_transaction_signal, note )
}

void database::notify_prepare_snapshot_data_supplement(const prepare_snapshot_supplement_notification& note)
{
  HIVE_TRY_NOTIFY(_my->_prepare_snapshot_supplement_signal, note)
}

void database::notify_load_snapshot_data_supplement(const load_snapshot_supplement_notification& note)
{
  HIVE_TRY_NOTIFY(_my->_load_snapshot_supplement_signal, note)
}

void database::notify_comment_reward(const comment_reward_notification& note)
{
  HIVE_TRY_NOTIFY(_my->_comment_reward_signal, note)
}

void database::notify_end_of_syncing()
{
  flush_to_all_storages( true );
#ifndef IS_TEST_NET
  // Blocks arrive every 3 seconds in live mode, so state is flushed far more often than during
  // massive/P2P sync where flush-state-interval trades crash freshness for throughput. The live
  // cadence is configurable (flush-state-interval-live) rather than hardcoded, so operators can
  // see and change the value that is actually in effect (issue #869).
  ilog( "Entering live mode: switching flush interval from ${old} to ${live} block(s).",
        ("old", _flush_blocks)("live", _live_flush_blocks) );
  set_flush_interval( _live_flush_blocks );
#endif
  get_comments_handler().on_end_of_syncing();

  HIVE_TRY_NOTIFY(_my->_end_of_syncing_signal)
}

void database::notify_pre_apply_custom_operation( const custom_operation_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_pre_apply_custom_operation_signal, note )
}

void database::notify_post_apply_custom_operation( const custom_operation_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_post_apply_custom_operation_signal, note )
}

void database::notify_finish_push_block( const block_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_finish_push_block_signal, note )
}

void database::notify_wipe()
{
  HIVE_TRY_NOTIFY(_my->_wipe_signal)
}

void database::notify_flush( bool force_storage_flush )
{
  HIVE_TRY_NOTIFY( _my->_flush_signal, force_storage_flush )
}

void database::notify_pre_reindex( const reindex_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_pre_reindex_signal, note )
}

void database::notify_post_reindex( const reindex_notification& note )
{
  HIVE_TRY_NOTIFY( _my->_post_reindex_signal, note )
}

account_name_type database::get_scheduled_witness( uint32_t slot_num )const
{
  const dynamic_global_property_object& dpo = get_dynamic_global_properties();
  const witness_schedule_object& wso = get_witness_schedule_object();
  uint64_t current_aslot = dpo.get_current_aslot() + slot_num;
  return wso.current_shuffled_witnesses[ current_aslot % wso.num_scheduled_witnesses ];
}

fc::time_point_sec database::get_slot_time(uint32_t slot_num)const
{
  if( slot_num == 0 )
    return fc::time_point_sec();

  auto interval = HIVE_BLOCK_INTERVAL;
  const dynamic_global_property_object& dpo = get_dynamic_global_properties();

  if( head_block_num() == 0 )
  {
    // n.b. first block is at genesis_time plus one block interval
    fc::time_point_sec genesis_time = dpo.get_head_block_time();
    return genesis_time + slot_num * interval;
  }

  int64_t head_block_abs_slot = head_block_time().sec_since_epoch() / interval;
  fc::time_point_sec head_slot_time( head_block_abs_slot * interval );

  // "slot 0" is head_slot_time
  // "slot 1" is head_slot_time,
  //   plus maint interval if head block is a maint block
  //   plus block interval if head block is not a maint block
  return head_slot_time + (slot_num * interval);
}

uint32_t database::get_slot_at_time(fc::time_point_sec when)const
{
  fc::time_point_sec first_slot_time = get_slot_time( 1 );
  if( when < first_slot_time )
    return 0;
  return (when - first_slot_time).to_seconds() / HIVE_BLOCK_INTERVAL + 1;
}

/**
  *  Converts given HIVE into HBD as author reward and adds it to to_account.
  */
std::pair< HBD_asset, HIVE_asset > database::award_hbd( const account_object& to_account, temp_HIVE_balance& hive_balance, bool is_reward )
{
  std::pair< HBD_asset, HIVE_asset > assets;
  HIVE_asset hive = hive_balance;

  try
  {
    if( hive.get_amount() == 0 )
      return assets;

    const auto& exchange_rate = get_hbd_price();
    const auto& gpo = get_dynamic_global_properties();

    if( !exchange_rate.is_null() )
    {
      temp_HIVE_balance to_hbd_balance;
      auto to_hbd = ( gpo.get_hbd_print_rate() * hive_balance.as_asset() ) / HIVE_100_PERCENT;
      to_hbd_balance.transfer_from( hive_balance, to_hbd );

      temp_HBD_balance hbd_balance;
      modify( gpo, [&]( dynamic_global_property_object& p )
      {
        hbd_balance = p.convert_HIVE_to_HBD( to_hbd_balance, exchange_rate );
      } );

      assets.first = hbd_balance;
      assets.second = hive_balance;

      if( is_reward )
      {
        adjust_reward_balance( to_account, hbd_balance, hbd_balance.as_asset() );
        adjust_reward_balance( to_account, hive_balance, hive_balance.as_asset() );
      }
      else
      {
        adjust_balance( to_account, hbd_balance, hbd_balance.as_asset() );
        adjust_balance( to_account, hive_balance, hive_balance.as_asset() );
      }
    }
    else
    {
      assets.second = hive_balance;
      adjust_balance( to_account, hive_balance, hive_balance.as_asset() );
    }
  }
  FC_CAPTURE_LOG_AND_RETHROW( (to_account.get_name())(hive) )

  return assets;
}

VEST_asset database::adjust_account_vesting_balance(const account_object& to_account, temp_HIVE_balance& liquid, bool is_reward, Before&& before_vesting_callback )
{
  HIVE_asset liquid_amount = liquid;
  try
  {
    const auto& cprops = get_dynamic_global_properties();
    auto _now = cprops.get_head_block_time();
    temp_VEST_balance new_vest_balance;
    modify( cprops, [&]( dynamic_global_property_object& props )
    {
      new_vest_balance = props.convert_HIVE_to_VESTS( liquid, is_reward );
    } );

    VEST_asset new_vesting = new_vest_balance.as_asset();
    before_vesting_callback( new_vesting );
    if( !is_reward && has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().regenerate_rc_mana( to_account, _now );
    modify( to_account, [&]( account_object& a )
    {
      if( is_reward )
      {
        a.access_vest_rewards().transfer_from( new_vest_balance );
        a.access_vest_rewards_as_hive().transfer_from( liquid );
      }
      else
      {
        if( has_hardfork( HIVE_HARDFORK_0_20 ) )
          util::update_manabar( cprops, a, new_vesting.get_amount(), has_hardfork( HIVE_HARDFORK_1_29_DOWNVOTE_MANA_OVERFLOW ) );
        a.access_vesting().transfer_from( new_vest_balance );
      }
    } );
    if( !is_reward && has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().update_account_after_vest_change( to_account, _now );

    return new_vesting;
  }
  FC_CAPTURE_AND_RETHROW( (to_account.get_name())(liquid_amount) )
}

/**
  * @param to_account - the account to receive the new vesting shares
  * @param liquid     - temp_HIVE_balance fully consumed during conversion to vesting shares
  */
VEST_asset database::create_vesting( const account_object& to_account, temp_HIVE_balance& liquid, bool is_reward )
{
  return create_vesting2( *this, to_account, liquid, is_reward, []( VEST_asset vests_created ){} );
}

fc::sha256 database::get_pow_target()const
{
  const auto& dgp = get_dynamic_global_properties();
  fc::sha256 target;
  target._hash[0] = -1;
  target._hash[1] = -1;
  target._hash[2] = -1;
  target._hash[3] = -1;
  target = target >> ((dgp.get_current_pow_witnesses()/4)+4);
  return target;
}

uint32_t database::get_pow_summary_target()const
{
  const dynamic_global_property_object& dgp = get_dynamic_global_properties();
  if( dgp.get_current_pow_witnesses() >= 1004 )
    return 0;

  if( has_hardfork( HIVE_HARDFORK_0_16__551 ) )
    return (0xFE00 - 0x0040 * dgp.get_current_pow_witnesses() ) << 0x10;
  else
    return (0xFC00 - 0x0040 * dgp.get_current_pow_witnesses()) << 0x10;
}

void database::adjust_proxied_witness_votes( const account_object& a,
                        const std::array< share_type, HIVE_MAX_PROXY_RECURSION_DEPTH+1 >& delta,
                        int depth )
{
  if( a.has_proxy() )
  {
    /// nested proxies are not supported, vote will not propagate
    if( depth >= HIVE_MAX_PROXY_RECURSION_DEPTH )
      return;

    const auto& proxy = get_account( a.get_proxy() );

    modify( proxy, [&]( account_object& a )
    {
      for( int i = HIVE_MAX_PROXY_RECURSION_DEPTH - depth - 1; i >= 0; --i )
      {
        a.proxied_vsf_votes[i+depth] += delta[i];
      }
    } );

    adjust_proxied_witness_votes( proxy, delta, depth + 1 );
  }
  else
  {
    share_type total_delta = 0;
    for( int i = HIVE_MAX_PROXY_RECURSION_DEPTH - depth; i >= 0; --i )
      total_delta += delta[i];
    adjust_witness_votes( a, total_delta );
  }
}

void database::adjust_proxied_witness_votes( const account_object& a, share_type delta, int depth )
{
  if( a.has_proxy() )
  {
    /// nested proxies are not supported, vote will not propagate
    if( depth >= HIVE_MAX_PROXY_RECURSION_DEPTH )
      return;

    const auto& proxy = get_account( a.get_proxy() );

    modify( proxy, [&]( account_object& a )
    {
      a.proxied_vsf_votes[depth] += delta;
    } );

    adjust_proxied_witness_votes( proxy, delta, depth + 1 );
  }
  else
  {
    adjust_witness_votes( a, delta );
  }
}

void database::nullify_proxied_witness_votes( const account_object& a )
{
  std::array<share_type, HIVE_MAX_PROXY_RECURSION_DEPTH + 1> delta;
  delta[ 0 ] = -a.get_direct_governance_vote_power();
  for( int i = 0; i < HIVE_MAX_PROXY_RECURSION_DEPTH; ++i )
    delta[ i + 1 ] = -a.proxied_vsf_votes[ i ];
  adjust_proxied_witness_votes( a, delta );
}

bool database::collect_account_total_balance( const account_object& account, HIVE_asset* total_hive, HBD_asset* total_hbd, VEST_asset* total_vests )
{
  const auto& gpo = get_dynamic_global_properties();

  *total_hive = account.get_vesting() * gpo.get_vesting_share_price();
  *total_vests = account.get_vesting();
  *total_hive += account.get_vest_rewards_as_hive();
  *total_vests += account.get_vest_rewards();

  *total_hive += account.get_hive_balance();
  *total_hive += account.get_hive_savings();
  *total_hive += account.get_hive_rewards();

  *total_hbd = account.get_hbd_balance();
  *total_hbd += account.get_hbd_savings();
  *total_hbd += account.get_hbd_rewards();

  return ( total_hive->amount.value != 0 ) || ( total_hbd->amount.value != 0 ) || ( total_vests->amount.value != 0 );
}

temp_HIVE_balance database::liquify_reward_balance( const account_object& account )
{
  temp_VEST_balance reward_vests;
  temp_HIVE_balance reward_hive;
  modify( account, [&]( account_object& a )
  {
    a.access_vest_rewards().transfer_to( reward_vests );
    a.access_vest_rewards_as_hive().transfer_to( reward_hive );
  } );

  modify( get_dynamic_global_properties(), [&]( dynamic_global_property_object& g )
  {
    g.access_pending_rewarded_vesting_hive() -= reward_hive.as_asset();
    g.burn_VESTS( reward_vests, true );
  } );

  return reward_hive;
}

void database::clear_null_account_balance()
{
  if( !has_hardfork( HIVE_HARDFORK_0_14__327 ) ) return;

  const auto& gpo = get_dynamic_global_properties();

  const auto& null_account = get_account( HIVE_NULL_ACCOUNT );
  HIVE_asset total_hive;
  HBD_asset total_hbd;
  VEST_asset total_vests;

  if( !( collect_account_total_balance( null_account, &total_hive, &total_hbd, &total_vests ) ) )
    return;

  operation vop_op = clear_null_account_balance_operation();
  clear_null_account_balance_operation& vop = vop_op.get< clear_null_account_balance_operation >();
  if( total_hive.amount.value > 0 )
    vop.total_cleared.push_back( total_hive.to_asset() );
  if( total_vests.amount.value > 0 )
    vop.total_cleared.push_back( total_vests.to_asset() );
  if( total_hbd.amount.value > 0 )
    vop.total_cleared.push_back( total_hbd.to_asset() );
  pre_push_virtual_operation( *this, vop_op );

  /////////////////////////////////////////////////////////////////////////////////////

  temp_HIVE_balance hive_balance;
  temp_HBD_balance hbd_balance;

  if( null_account.get_hive_balance().amount > 0 )
  {
    auto hive = null_account.get_hive_balance();
    adjust_balance( null_account, hive_balance, -hive );
  }

  if( null_account.get_hive_savings().amount > 0 )
  {
    auto hive = null_account.get_hive_savings();
    adjust_savings_balance( null_account, hive_balance, -hive );
  }

  if( null_account.get_hbd_balance().amount > 0 )
  {
    auto hbd = null_account.get_hbd_balance();
    adjust_balance( null_account, hbd_balance, -hbd );
  }

  if( null_account.get_hbd_savings().amount > 0 )
  {
    auto hbd = null_account.get_hbd_savings();
    adjust_savings_balance( null_account, hbd_balance, -hbd );
  }

  if( null_account.get_vesting().amount > 0 )
  {
    auto _now = gpo.get_head_block_time();

    if( has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().regenerate_rc_mana( null_account, _now ); //we could just always set RC value on 'null' to 0
    temp_VEST_balance vests_to_burn;
    modify( null_account, [&]( account_object& a )
    {
      vests_to_burn.transfer_from( a.access_vesting() );
      a.sum_delayed_votes = 0;
      a.delayed_votes.clear();
    } );
    if( has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().update_account_after_vest_change( null_account, _now );

    modify( gpo, [&]( dynamic_global_property_object& g )
    {
      auto hive_from_vests = g.convert_VESTS_to_HIVE( vests_to_burn );
      hive_balance.transfer_from( hive_from_vests );
    } );
  }

  if( null_account.get_hive_rewards().amount > 0 )
  {
    auto hive = null_account.get_hive_rewards();
    adjust_reward_balance( null_account, hive_balance, -hive );
  }

  if( null_account.get_hbd_rewards().amount > 0 )
  {
    auto hbd = null_account.get_hbd_rewards();
    adjust_reward_balance( null_account, hbd_balance, -hbd );
  }

  if( null_account.get_vest_rewards().amount > 0 )
  {
    temp_HIVE_balance reward_hive = liquify_reward_balance( null_account );
    hive_balance.transfer_from( reward_hive );
  }

  //////////////////////////////////////////////////////////////

  if( not hive_balance.is_empty() )
  {
    modify( gpo, [&]( dynamic_global_property_object& g )
    {
      g.burn_HIVE( hive_balance );
    } );
  }

  if( not hbd_balance.is_empty() )
  {
    modify( gpo, [&]( dynamic_global_property_object& g )
    {
      g.burn_HBD( hbd_balance, get_hbd_price(), true );
    } );
  }

  post_push_virtual_operation( *this, vop_op );
}

void database::consolidate_treasury_balance()
{
  if( !has_hardfork( HIVE_HARDFORK_1_24_TREASURY_RENAME ) )
    return;

  auto treasury_name = get_treasury_name();
  auto old_treasury_name = get_treasury_name( HIVE_HARDFORK_1_24_TREASURY_RENAME - 1 );

  const auto& old_treasury_account = get_account( old_treasury_name );
  HIVE_asset total_hive;
  HBD_asset total_hbd;
  VEST_asset total_vests;

  if( treasury_name == old_treasury_name || //ABW: once we actually include change of treasury in HF24 that part of condition can be removed
    !( collect_account_total_balance( old_treasury_account, &total_hive, &total_hbd, &total_vests ) ) )
    return;

  const auto& treasury_account = get_treasury();

  operation vop_op = consolidate_treasury_balance_operation();
  consolidate_treasury_balance_operation& vop = vop_op.get< consolidate_treasury_balance_operation >();
  if( total_hive.amount.value > 0 )
    vop.total_moved.push_back( total_hive.to_asset() );
  if( total_vests.amount.value > 0 )
    vop.total_moved.push_back( total_vests.to_asset() );
  if( total_hbd.amount.value > 0 )
    vop.total_moved.push_back( total_hbd.to_asset() );
  pre_push_virtual_operation( *this, vop_op );

  /////////////////////////////////////////////////////////////////////////////////////

  if( old_treasury_account.get_hive_balance().amount > 0 )
  {
    temp_HIVE_balance transfer;
    adjust_balance( old_treasury_account, transfer, -old_treasury_account.get_hive_balance() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_hive_savings().amount > 0 )
  {
    temp_HIVE_balance transfer;
    adjust_savings_balance( old_treasury_account, transfer, -old_treasury_account.get_hive_savings() );
    adjust_savings_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_hbd_balance().amount > 0 )
  {
    temp_HBD_balance transfer;
    adjust_balance( old_treasury_account, transfer, -old_treasury_account.get_hbd_balance() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_hbd_savings().amount > 0 )
  {
    temp_HBD_balance transfer;
    adjust_savings_balance( old_treasury_account, transfer, -old_treasury_account.get_hbd_savings() );
    adjust_savings_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_vesting().amount > 0 )
  {
    //note that if we wanted to move vests in vested form it would complicate delayed_votes part;
    //not that treasury could gain anything from vests anyway, so it is better to liquify them
    temp_VEST_balance vests_to_liquify;
    modify( old_treasury_account, [&]( account_object& a )
    {
      vests_to_liquify.transfer_from( a.access_vesting() );
      a.sum_delayed_votes = 0;
      a.delayed_votes.clear();
    } );

    temp_HIVE_balance liquified;
    modify( get_dynamic_global_properties(), [&]( dynamic_global_property_object& g )
    {
      liquified = g.convert_VESTS_to_HIVE( vests_to_liquify );
    } );
    adjust_balance( treasury_account, liquified, liquified.as_asset() );
  }

  if( old_treasury_account.get_hive_rewards().amount > 0 )
  {
    temp_HIVE_balance transfer;
    adjust_reward_balance( old_treasury_account, transfer, -old_treasury_account.get_hive_rewards() );
    adjust_reward_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_hbd_rewards().amount > 0 )
  {
    temp_HBD_balance transfer;
    adjust_reward_balance( old_treasury_account, transfer, -old_treasury_account.get_hbd_rewards() );
    adjust_reward_balance( treasury_account, transfer, transfer.as_asset() );
  }

  if( old_treasury_account.get_vest_rewards().amount > 0 )
  {
    temp_HIVE_balance reward_hive = liquify_reward_balance( old_treasury_account );
    adjust_balance( treasury_account, reward_hive, reward_hive.as_asset() );
  }

  //////////////////////////////////////////////////////////////

  post_push_virtual_operation( *this, vop_op );
}

void database::lock_account( const account_object& account )
{
  authority locked_auth;
  locked_auth.weight_threshold = 1;
  auto* account_auth = find< account_authority_object, by_account >( account.get_name() );
  if( account_auth == nullptr )
  {
    create< account_authority_object >( account, locked_auth, locked_auth, locked_auth );
  }
  else
  {
    modify( *account_auth, [&]( account_authority_object& auth )
    {
      auth.set_owner( locked_auth, head_block_time() );
      auth.set_active( locked_auth );
      auth.set_posting( locked_auth );
    } );
  }

  modify( account, []( account_object& a )
  {
    a.set_recovery_account( a );
    a.memo_key = public_key_type();
  } );

  auto rec_req = find< account_recovery_request_object, by_account >( account.get_name() );
  if( rec_req )
    remove( *rec_req );

  auto change_request = find< change_recovery_account_request_object, by_account >( account.get_name() );
  if( change_request )
    remove( *change_request );
}

void database::restore_accounts( const std::set< std::string >& restored_accounts )
{
  const auto& hardforks = get_hardfork_property_object();

  const auto& treasury_account = get_treasury();
  auto treasury_name = get_treasury_name();

  for( auto& name : restored_accounts )
  {
    auto found = hardforks.h23_balances.find( name );

    if( found == hardforks.h23_balances.end() )
    {
      #ifndef IS_TEST_NET
        ilog( "The account ${acc} hadn't removed balances, balances can't be restored", ( "acc", name ) );
      #endif
      continue;
    }

    const auto* account_ptr = find_account( name );
    if( account_ptr == nullptr )
    {
      ilog( "The account ${acc} doesn't exist at all, balances can't be restored", ( "acc", name ) );
      continue;
    }

    {
      temp_HBD_balance transfer;
      adjust_balance( treasury_account, transfer, -found->second.hbd_balance );
      adjust_balance( *account_ptr, transfer, transfer.as_asset() );
    }
    {
      temp_HIVE_balance transfer;
      adjust_balance( treasury_account, transfer, -found->second.hive_balance );
      adjust_balance( *account_ptr, transfer, transfer.as_asset() );
    }

    operation vop = hardfork_hive_restore_operation( name, treasury_name, found->second.hbd_balance, found->second.hive_balance );
    push_virtual_operation( *this, vop );

    ilog( "Balances ${hbd} and ${hive} for the account ${acc} were restored", ( "hbd", found->second.hbd_balance )( "hive", found->second.hive_balance )( "acc", name ) );
  }
}

void database::clear_accounts( const std::set< std::string >& cleared_accounts )
{
  auto treasury_name = get_treasury_name();
  for( const auto& account_name : cleared_accounts )
  {
    const auto* account_ptr = find_account( account_name );
    if( account_ptr == nullptr )
      continue;

    clear_account( *account_ptr );
  }
}

void database::clear_account( const account_object& account )
{
  FC_ASSERT( has_hardfork( HIVE_HARDFORK_0_20 ) ); // routine assumes RC is already active

  const auto& account_name = account.get_name();
  FC_ASSERT( account_name != get_treasury_name(), "Can't clear treasury account" );

  const auto& treasury_account = get_treasury();
  const auto& cprops = get_dynamic_global_properties();
  auto now = cprops.get_head_block_time();

  hardfork_hive_operation vop( account_name, treasury_account.get_name() );

  HIVE_asset total_transferred_hive( 0 );
  HBD_asset total_transferred_hbd( 0 );
  VEST_asset total_converted_vests( 0 );
  HIVE_asset total_hive_from_vests( 0 );

  if( account.get_vesting().amount > 0 )
  {
    rc().regenerate_rc_mana( account, now );

    // Remove all active delegations
    VEST_asset freed_delegations( 0 );

    const auto& delegation_idx = get_index< vesting_delegation_index, by_delegation >();
    auto delegation_itr = delegation_idx.lower_bound( account.get_id() );
    while( delegation_itr != delegation_idx.end() && delegation_itr->get_delegator() == account.get_id() )
    {
      const auto& delegation = *delegation_itr;
      const auto& delegatee = get_account( delegation_itr->get_delegatee() );
      ++delegation_itr;

      vop.other_affected_accounts.emplace_back( delegatee.get_name() );

      rc().regenerate_rc_mana( delegatee, now );
      modify( delegatee, [&]( account_object& a )
      {
        util::update_manabar( cprops, a );
        a.access_received_vesting() -= delegation.get_vesting();
        freed_delegations += delegation.get_vesting();

        a.voting_manabar.use_mana( delegation.get_vesting().amount.value );

        a.downvote_manabar.use_mana(
          fc::uint128_to_int64( ( uint128_t( delegation.get_vesting().amount.value ) * cprops.get_downvote_pool_percent() ) /
          HIVE_100_PERCENT ) );
      } );

      remove( delegation );

      rc().update_account_after_vest_change( delegatee, now, true, true );
    }

    // Remove pending expired delegations
    const auto& exp_delegation_idx = get_index< vesting_delegation_expiration_index, by_account_expiration >();
    auto exp_delegation_itr = exp_delegation_idx.lower_bound( account.get_id() );
    while( exp_delegation_itr != exp_delegation_idx.end() && exp_delegation_itr->get_delegator() == account.get_id() )
    {
      auto& delegation = *exp_delegation_itr;
      ++exp_delegation_itr;

      freed_delegations += delegation.get_vesting();
      remove( delegation );
    }

    total_converted_vests += account.get_vesting();
    adjust_proxied_witness_votes( account, -account.get_vesting().amount );

    temp_VEST_balance vests_to_convert;
    modify( account, [&]( account_object& a )
    {
      util::update_manabar( cprops, a );
      a.voting_manabar.current_mana = 0;
      a.downvote_manabar.current_mana = 0;
      vests_to_convert.transfer_from( a.access_vesting() );
      //FC_ASSERT( a.delegated_vesting_shares == freed_delegations, "Inconsistent amount of delegations" );
      a.access_delegated_vesting() = VEST_asset( 0 );
      a.vesting_withdraw_rate.amount = 0;
      a.next_vesting_withdrawal = fc::time_point_sec::maximum();
      a.to_withdraw.amount = 0;
      a.withdrawn.amount = 0;

      if( has_hardfork( HIVE_HARDFORK_1_24 ) )
      {
        a.delayed_votes.clear();
        a.sum_delayed_votes = 0;
      }
    } );
    rc().update_account_after_vest_change( account, now, true, true );

    temp_HIVE_balance hive_from_vests;
    modify( cprops, [&]( dynamic_global_property_object& o )
    {
      hive_from_vests = o.convert_VESTS_to_HIVE( vests_to_convert );
      total_hive_from_vests += hive_from_vests;
    } );
    adjust_balance( treasury_account, hive_from_vests, hive_from_vests.as_asset() );
  }

  remove_pending_escrows( account, account_name );

  // Remove open limit orders (return balance to account - compare with clear_expired_orders())
  remove_pending_limit_orders( account, account_name );

  remove_pending_conversion_requests( account );

  remove_pending_savings_withdraws( account, account_name );

  // Touch HBD balances (to be sure all interests are added to balances)
  if( has_hardfork( HIVE_HARDFORK_1_24 ) )
  {
    temp_HBD_balance zero_hbd;
    adjust_balance( account, zero_hbd, HBD_asset( 0 ) );
    adjust_savings_balance( account, zero_hbd, HBD_asset( 0 ) );
    adjust_reward_balance( account, zero_hbd, HBD_asset( 0 ) );
  }

  // Remove remaining savings balances
  total_transferred_hive += account.get_hive_savings();
  total_transferred_hbd += account.get_hbd_savings();
  {
    temp_HIVE_balance transfer;
    adjust_savings_balance( account, transfer, -account.get_hive_savings() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }
  {
    temp_HBD_balance transfer;
    adjust_savings_balance( account, transfer, -account.get_hbd_savings() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }

  // Remove HBD and HIVE balances
  total_transferred_hive += account.get_hive_balance();
  total_transferred_hbd += account.get_hbd_balance();
  {
    temp_HIVE_balance transfer;
    adjust_balance( account, transfer, -account.get_hive_balance() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }
  {
    temp_HBD_balance transfer;
    adjust_balance( account, transfer, -account.get_hbd_balance() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }

  // Transfer reward balances
  total_transferred_hive += account.get_hive_rewards();
  total_transferred_hbd += account.get_hbd_rewards();
  {
    temp_HIVE_balance transfer;
    adjust_reward_balance( account, transfer, -account.get_hive_rewards() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }
  {
    temp_HBD_balance transfer;
    adjust_reward_balance( account, transfer, -account.get_hbd_rewards() );
    adjust_balance( treasury_account, transfer, transfer.as_asset() );
  }

  // Convert and transfer vesting rewards
  total_converted_vests += account.get_vest_rewards();
  total_hive_from_vests += account.get_vest_rewards_as_hive();
  {
    temp_HIVE_balance reward_hive = liquify_reward_balance( account );
    adjust_balance( treasury_account, reward_hive, reward_hive.as_asset() );
  }

  vop.hbd_transferred = total_transferred_hbd;
  vop.hive_transferred = total_transferred_hive;
  vop.vests_converted = total_converted_vests;
  vop.total_hive_from_vests = total_hive_from_vests;

  gather_balance( account_name, vop.hive_transferred, vop.hbd_transferred );

  push_virtual_operation( *this, vop );
}

void database::process_proposals( const block_notification& note )
{
  if( has_hardfork( HIVE_HARDFORK_0_21_PROPOSALS ) )
  {
    dhf_processor dhf( *this );
    dhf.run( note );
  }
}

void database::process_delayed_voting( const block_notification& note )
{
  if( has_hardfork( HIVE_HARDFORK_1_24 ) )
  {
    delayed_voting dv( *this );
    dv.run( note.get_block_timestamp() );
  }
}

/**
  * This method updates recent_claims in the reward_fund_object when a comment's rshares2 changes
  * from old_rshares2 to new_rshares2. Only called pre-HF17 where recent_claims stores the sum of
  * all outstanding rshares2 (without decay).
  */
void database::adjust_rshares2( fc::uint128_t old_rshares2, fc::uint128_t new_rshares2 )
{
  modify( get_reward_fund(), [&]( reward_fund_object& rfo )
  {
    rfo.access_recent_claims() -= old_rshares2;
    rfo.access_recent_claims() += new_rshares2;
  } );
}

void database::update_owner_authority( const account_object& account, const authority& owner_authority )
{
  if( head_block_num() >= HIVE_OWNER_AUTH_HISTORY_TRACKING_START_BLOCK_NUM )
  {
    create< owner_authority_history_object >( account, get< account_authority_object, by_account >( account.get_name() ).get_owner(), head_block_time() );
  }

  modify( get< account_authority_object, by_account >( account.get_name() ), [&]( account_authority_object& auth )
  {
    auth.set_owner( owner_authority, head_block_time() );
  } );
}


/**
  *  Overall the network has an inflation rate of 102% of virtual hive per year
  *  90% of inflation is directed to vesting shares
  *  10% of inflation is directed to subjective proof of work voting
  *  1% of inflation is directed to liquidity providers
  *  1% of inflation is directed to block producers
  *
  *  This method pays out vesting and reward shares every block, and liquidity shares once per day.
  *  This method does not pay out witnesses.
  */
void database::process_funds()
{
  const auto& props = get_dynamic_global_properties();
  const auto& wso = get_witness_schedule_object();
  const auto& exchange_rate = get_hbd_price();

  if( has_hardfork( HIVE_HARDFORK_0_16__551) )
  {
    /**
      * At block 7,000,000 have a 9.5% instantaneous inflation rate, decreasing to 0.95% at a rate of 0.01%
      * every 250k blocks. This narrowing will take approximately 20.5 years and will complete on block 220,750,000
      */
    int64_t start_inflation_rate = int64_t( HIVE_INFLATION_RATE_START_PERCENT );
    int64_t inflation_rate_adjustment = int64_t( head_block_num() / HIVE_INFLATION_NARROWING_PERIOD );
    int64_t inflation_rate_floor = int64_t( HIVE_INFLATION_RATE_STOP_PERCENT );

    // below subtraction cannot underflow int64_t because inflation_rate_adjustment is <2^32
    int64_t current_inflation_rate = std::max( start_inflation_rate - inflation_rate_adjustment, inflation_rate_floor );

    HIVE_asset new_hive( 0 );
    if( has_hardfork( HIVE_HARDFORK_1_28_NO_DHF_HBD_IN_INFLATION ) )
    {
      FC_ASSERT( exchange_rate.is_null() == false );

      const auto& treasury_account = get_treasury();
      const HBD_asset hbd_supply_without_treasury = props.get_current_hbd_supply() - treasury_account.get_hbd_balance();
      FC_ASSERT( hbd_supply_without_treasury.amount.value >= 0 ); // ABW: not needed
      const auto virtual_supply_without_treasury = hbd_supply_without_treasury * exchange_rate + props.get_current_supply();

      new_hive = ( virtual_supply_without_treasury * current_inflation_rate ) / (int64_t(HIVE_100_PERCENT) * int64_t(HIVE_BLOCKS_PER_YEAR));
    }
    else
    {
      new_hive = ( props.get_virtual_supply() * current_inflation_rate ) / (int64_t(HIVE_100_PERCENT) * int64_t(HIVE_BLOCKS_PER_YEAR));
    }

    auto content_reward = ( new_hive * props.get_content_reward_percent() ) / HIVE_100_PERCENT;
    auto vesting_reward = ( new_hive * props.get_vesting_reward_percent() ) / HIVE_100_PERCENT;
    auto dhf_new_funds = ( new_hive * props.get_proposal_fund_percent() ) / HIVE_100_PERCENT;
    auto witness_reward = new_hive - content_reward - vesting_reward - dhf_new_funds;

    const auto& cwit = get_witness( props.get_current_witness() );
    witness_reward *= HIVE_MAX_WITNESSES;

    if( cwit.schedule == witness_object::timeshare )
      witness_reward *= wso.timeshare_weight;
    else if( cwit.schedule == witness_object::miner )
      witness_reward *= wso.miner_weight;
    else if( cwit.schedule == witness_object::elected )
      witness_reward *= wso.elected_weight;
    else
    {
      push_virtual_operation( *this, system_warning_operation( FC_LOG_MESSAGE( warn,
        "Encountered unknown witness type for witness: ${w}", ( "w", cwit.owner ) ).get_message() ) );
    }

    witness_reward /= wso.witness_pay_normalization_factor;

    new_hive = content_reward + vesting_reward + witness_reward;

    // Issue HIVE and HBD first, then distribute
    temp_HIVE_balance hive_issued;
    temp_HBD_balance hbd_issued;
    modify( props, [&]( dynamic_global_property_object& p )
    {
      temp_HIVE_balance to_hbd;
      hive_issued = p.issue_HIVE( new_hive + dhf_new_funds );
      to_hbd.transfer_from( hive_issued, dhf_new_funds );
      p.access_total_vesting_fund_hive().transfer_from( hive_issued, vesting_reward );
      hbd_issued = p.convert_HIVE_to_HBD( to_hbd, exchange_rate, false );
      p.add_to_dhf_interval_ledger( hbd_issued );
    } );

    // Distribute content reward to reward funds
    pay_reward_funds( hive_issued, content_reward );
    // Distribute DHF HBD to treasury
    if( hbd_issued.as_asset().get_amount() != 0 )
      adjust_balance( get_treasury_name(), hbd_issued, hbd_issued.as_asset() );

    // Create vesting for witness and account for it in temp
    temp_HIVE_balance witness_reward_balance;
    witness_reward_balance.transfer_from( hive_issued, witness_reward );
    auto vop = producer_reward_operation( cwit.owner, asset( 0, VESTS_SYMBOL ) );
    create_vesting2( *this, get_account( cwit.owner ), witness_reward_balance, false,
      [&]( const VEST_asset& vesting_shares )
      {
        vop.vesting_shares = vesting_shares.to_asset();
        pre_push_virtual_operation( *this, vop );
      } );
    post_push_virtual_operation( *this, vop );
  }
  else
  {
    auto content_reward = get_content_reward();
    auto curate_reward = get_curation_reward();
    auto witness_pay = get_producer_reward();
    auto vesting_reward = content_reward + curate_reward + witness_pay;

    content_reward = content_reward + curate_reward;

    if( props.get_head_block_number() < HIVE_START_VESTING_BLOCK )
      vesting_reward = HIVE_asset( 0 );
    else
      vesting_reward *= 9;

    temp_HIVE_balance hive_issued;
    modify( props, [&]( dynamic_global_property_object& p )
    {
      hive_issued = p.issue_HIVE( content_reward + witness_pay + vesting_reward );
    } );

    pay_reward_funds( hive_issued, content_reward );

    /// pay witness in vesting shares
    const auto& witness_account = get_account( props.get_current_witness() );
    if( props.get_head_block_number() >= HIVE_START_MINER_VOTING_BLOCK || ( witness_account.get_vesting().amount.value == 0 ) )
    {
      temp_HIVE_balance witness_pay_balance;
      witness_pay_balance.transfer_from( hive_issued, witness_pay );
      auto vop = producer_reward_operation( witness_account.get_name(), asset( 0, VESTS_SYMBOL ) );
      create_vesting2( *this, witness_account, witness_pay_balance, false,
        [&]( const VEST_asset& vesting_shares )
        {
          vop.vesting_shares = vesting_shares.to_asset();
          pre_push_virtual_operation( *this, vop );
        } );
      post_push_virtual_operation( *this, vop );
    }
    else
    {
      modify( get_account( witness_account.get_name() ), [&]( account_object& a )
      {
        a.access_hive_balance().transfer_from( hive_issued, witness_pay );
      } );
      push_virtual_operation( *this, producer_reward_operation( witness_account.get_name(), witness_pay.to_asset() ) );
    }

    modify( props, [&]( dynamic_global_property_object& p )
    {
      p.access_total_vesting_fund_hive().transfer_from( hive_issued, vesting_reward );
    } );
  }
}

void database::process_subsidized_accounts()
{
  const witness_schedule_object& wso = get_witness_schedule_object();
  const dynamic_global_property_object& gpo = get_dynamic_global_properties();

  // Update global pool.
  modify( gpo, [&]( dynamic_global_property_object& g )
  {
    g.set_available_account_subsidies( rd_apply( wso.account_subsidy_rd, g.get_available_account_subsidies() ) );
  } );

  // Update per-witness pool for current witness.
  const witness_object& current_witness = get_witness( gpo.get_current_witness() );
  update_witness_schedule_for_elected( current_witness, wso.account_subsidy_witness_rd );
}

HIVE_asset database::get_liquidity_reward()const
{
  // There is no need to update virtual_supply to take into account treasury as it's done in process_funds
  if( has_hardfork( HIVE_HARDFORK_0_12__178 ) )
    return HIVE_asset( 0 );

  const auto& props = get_dynamic_global_properties();
  static_assert( HIVE_LIQUIDITY_REWARD_PERIOD_SEC == 60*60, "this code assumes a 1 hour time interval" ); // NOLINT(misc-redundant-expression)
  HIVE_asset percent( protocol::calc_percent_reward_per_hour< HIVE_LIQUIDITY_APR_PERCENT >( props.get_virtual_supply().amount ) );
  return std::max( percent, HIVE_MIN_LIQUIDITY_REWARD );
}

HIVE_asset database::get_content_reward()const
{
  // There is no need to update virtual_supply to take into account treasury as it's done in process_funds
  const auto& props = get_dynamic_global_properties();
  static_assert( HIVE_BLOCK_INTERVAL == 3, "this code assumes a 3-second time interval" );
  HIVE_asset percent( protocol::calc_percent_reward_per_block< HIVE_CONTENT_APR_PERCENT >( props.get_virtual_supply().amount ) );
  return std::max( percent, HIVE_MIN_CONTENT_REWARD );
}

HIVE_asset database::get_curation_reward()const
{
  // There is no need to update virtual_supply to take into account treasury as it's done in process_funds
  const auto& props = get_dynamic_global_properties();
  static_assert( HIVE_BLOCK_INTERVAL == 3, "this code assumes a 3-second time interval" );
  HIVE_asset percent( protocol::calc_percent_reward_per_block< HIVE_CURATE_APR_PERCENT >( props.get_virtual_supply().amount ) );
  return std::max( percent, HIVE_MIN_CURATE_REWARD );
}

HIVE_asset database::get_producer_reward()const
{
  // There is no need to update virtual_supply to take into account treasury as it's done in process_funds
  const auto& props = get_dynamic_global_properties();
  static_assert( HIVE_BLOCK_INTERVAL == 3, "this code assumes a 3-second time interval" );
  HIVE_asset percent( protocol::calc_percent_reward_per_block< HIVE_PRODUCER_APR_PERCENT >( props.get_virtual_supply().amount ) );
  return std::max( percent, HIVE_MIN_PRODUCER_REWARD );
}

HIVE_asset database::get_pow_reward()const
{
  // There is no need to update virtual_supply to take into account treasury as it's done in process_funds
  const auto& props = get_dynamic_global_properties();

#ifndef IS_TEST_NET
  /// 0 block rewards until at least HIVE_MAX_WITNESSES have produced a POW
  if( props.get_current_pow_witnesses() < HIVE_MAX_WITNESSES && props.get_head_block_number() < HIVE_START_VESTING_BLOCK )
    return HIVE_asset( 0 );
#endif

  static_assert( HIVE_BLOCK_INTERVAL == 3, "this code assumes a 3-second time interval" );
  static_assert( HIVE_MAX_WITNESSES == 21, "this code assumes 21 per round" );
  HIVE_asset percent( calc_percent_reward_per_round< HIVE_POW_APR_PERCENT >( props.get_virtual_supply().amount ) );
  return std::max( percent, HIVE_MIN_POW_REWARD );
}



uint16_t database::get_curation_rewards_percent() const
{
  if( has_hardfork( HIVE_HARDFORK_0_17__774 ) )
    return get_reward_fund().get_percent_curation_rewards();
  else if( has_hardfork( HIVE_HARDFORK_0_8__116 ) )
    return HIVE_1_PERCENT * 25;
  else
    return HIVE_1_PERCENT * 50;
}

void database::pay_reward_funds( temp_HIVE_balance& reward_balance, const HIVE_asset& content_reward )
{
  const auto& reward_idx = get_index< reward_fund_index, by_id >();
  HIVE_asset used_rewards( 0 );

  for( auto itr = reward_idx.begin(); itr != reward_idx.end(); ++itr )
  {
    // reward is a per block reward and the percents are 16-bit. This should never overflow
    auto r = ( content_reward * itr->get_percent_content_rewards() ) / HIVE_100_PERCENT;

    modify( *itr, [&]( reward_fund_object& rfo )
    {
      rfo.access_reward_balance().transfer_from( reward_balance, r );
    } );

    used_rewards += r;

    // Sanity check to ensure we aren't printing more HIVE than has been allocated through inflation
    // ABW: in case we ever have more than one fund, which might lead to their sum being less than
    // designated reward, we need to add burning of excess reward here
    FC_ASSERT( used_rewards == content_reward );
  }
}

HBD_asset database::to_hbd( const HIVE_asset& hive )const
{
  return util::to_hbd( get_hbd_price(), hive );
}

HIVE_asset database::to_hive( const HBD_asset& hbd )const
{
  return util::to_hive( get_hbd_price(), hbd );
}

void database::account_recovery_processing()
{
  // Clear expired recovery requests
  const auto& rec_req_idx = get_index< account_recovery_request_index, by_expiration >();
  auto rec_req = rec_req_idx.begin();

  while( rec_req != rec_req_idx.end() && rec_req->get_expiration_time() <= head_block_time() )
  {
    remove( *rec_req );
    rec_req = rec_req_idx.begin();
  }

  // Clear invalid historical authorities
  const auto& hist_idx = get_index< owner_authority_history_index >().indices(); //by id
  auto hist = hist_idx.begin();

  while( hist != hist_idx.end() && time_point_sec( hist->get_last_valid_time() + HIVE_OWNER_AUTH_RECOVERY_PERIOD ) < head_block_time() )
  {
    remove( *hist );
    hist = hist_idx.begin();
  }

  // Apply effective recovery_account changes
  const auto& change_req_idx = get_index< change_recovery_account_request_index, by_effective_date >();
  auto change_req = change_req_idx.begin();

  while( change_req != change_req_idx.end() && change_req->get_execution_time() <= head_block_time() )
  {
    const auto& account = get_account( change_req->get_account_to_recover() );
    account_name_type old_recovery_account_name;
    if( account.has_recovery_account() )
      old_recovery_account_name = get_account( account.get_recovery_account() ).get_name();
    const auto& new_recovery_account = get_account( change_req->get_recovery_account() );
    modify( account, [&]( account_object& a )
    {
      a.set_recovery_account( new_recovery_account );
    });

    push_virtual_operation( *this, changed_recovery_account_operation( account.get_name(), old_recovery_account_name, new_recovery_account.get_name() ));

    remove( *change_req );
    change_req = change_req_idx.begin();
  }
}

time_point_sec database::head_block_time()const
{
  return get_dynamic_global_properties().get_head_block_time();
}

uint32_t database::head_block_num()const
{
  return get_dynamic_global_properties().get_head_block_number();
}

block_id_type database::head_block_id()const
{
  return get_dynamic_global_properties().get_head_block_id();
}

uint32_t database::get_last_irreversible_block_num() const
{
  return _my->_last_irreversible_block_num.load( std::memory_order_acquire );
}

void database::set_last_irreversible_block_num(uint32_t block_num)
{
  //dlog("setting irreversible_block_num previous ${l}", ("l", last_irreversible_object->irreversible_block_num));
  FC_ASSERT(block_num >= last_irreversible_object->_irreversible_block_num, "Irreversible block can only move forward. Old: ${o}, new: ${n}",
    ("o", last_irreversible_object->_irreversible_block_num)("n", block_num));

  last_irreversible_object->_irreversible_block_num = block_num;
  _my->_last_irreversible_block_num.store( block_num, std::memory_order_release );
  //dlog("setting irreversible_block_num new ${l}", ("l", last_irreversible_object->irreversible_block_num));
}

void database::set_last_irreversible_block_data(std::shared_ptr<full_block_type> new_block)
{
  FC_ASSERT( new_block );
  FC_ASSERT(last_irreversible_object, "Premature access to non-initialized irreversible object data.");
  //dlog("setting irreversible_block_data previous ${l}", ("l", last_irreversible_object->irreversible_block_data));

  block_data_type& libd = last_irreversible_object->_irreversible_block_data;
  FC_ASSERT(new_block->get_block_num() >= protocol::block_header::num_from_id(libd._block_id),
            "Irreversible block can only move forward. Old: ${o}, new: ${n}",
              ("o", protocol::block_header::num_from_id(libd._block_id))
              ("n", new_block->get_block_num()));

  libd = *new_block;

  cached_lib.store( new_block );

  //dlog("setting irreversible_block_num new ${l}", ("l", last_irreversible_object->irreversible_block_data));
}

std::shared_ptr<full_block_type> database::get_last_irreversible_block_data() const
{
  FC_ASSERT(last_irreversible_object && "Premature access to non-initialized irreversible object data.");

  return cached_lib.load();
}

const irreversible_block_data_type* database::get_last_irreversible_object() const
{
  return last_irreversible_object;
}


//////////////////// private methods ////////////////////

void database::apply_block( const std::shared_ptr<full_block_type>& full_block, uint32_t skip, const block_flow_control* block_ctrl )
{ try {
  //fc::time_point begin_time = fc::time_point::now();

  // Skipping the duplicate check (replay, blocks under a checkpoint) also skips the records the check relies on later,
  // so a node that has just replayed or synced under a checkpoint would take a transaction that is already in a block
  // while every live node refuses it until it expires.  Keep the check, and so the records, for blocks whose
  // transactions can still be unexpired: a transaction expires at most HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION
  // after its block (one more hour of margin for the clock).  Valid history never fails the check.
  if( ( skip & skip_transaction_dupe_check ) &&
      fc::time_point( full_block->get_block_header().timestamp ) >
        fc::time_point::now() - fc::seconds( HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION + HIVE_MAX_TIME_UNTIL_EXPIRATION ) )
    skip &= ~skip_transaction_dupe_check;

  detail::with_skip_flags( *this, skip, [&]()
  {
    _apply_block( full_block, block_ctrl );
  } );

  /*try
  {
  /// check invariants
  if( is_in_control() || !( skip & skip_validate_invariants ) )
    validate_invariants();
  }
  FC_CAPTURE_AND_RETHROW( (next_block) );*/

  uint32_t block_num = full_block->get_block_num();

  //fc::time_point end_time = fc::time_point::now();
  //fc::microseconds dt = end_time - begin_time;
  if( _flush_blocks != 0 )
  {
    // _next_flush_block == 0 means nothing is scheduled yet - the node has just started, or the
    // interval has just changed - so flush right away and schedule from here.
    if( _next_flush_block == 0 || _next_flush_block == block_num )
    {
      // Schedule the following flush straight away. Resetting to 0 here would leave the next
      // block to do the scheduling, spending one block idle between every pair of flushes, so
      // an interval of N would flush every N+1 blocks -- most visibly with N == 1, which
      // flushed every second block despite the "after each block" intent (issue #869).
      _next_flush_block = schedule_next_flush_block( block_num );
      //ilog( "Flushing database shared memory at block ${b}", ("b", block_num) );
      flush_to_all_storages( false );
    }
  }

// capture only the block's identity, not the full block: exception captures are additive across
// rethrow sites, this exception can be sent to the offending peer inside a closing_connection_message,
// and a captured full block nests deeper than the serializer's unpack recursion limit
} FC_CAPTURE_AND_RETHROW((full_block->get_block_num())(full_block->get_block_id())) }

void database::apply_block_extended(
  const std::shared_ptr<full_block_type>& full_block,
  uint32_t skip /*= skip_nothing*/,
  const block_flow_control* block_ctrl /*= nullptr*/ )
{
  // Note that we're treating the block as completely new.
  BOOST_SCOPE_EXIT( this_ ) { this_->clear_tx_status(); } BOOST_SCOPE_EXIT_END
  set_tx_status( database::TX_STATUS_P2P_BLOCK );

  if( skip & skip_undo_block )
  {
    apply_block( full_block, skip, block_ctrl );
  }
  else
  {
    auto block_session = start_undo_session();
    apply_block( full_block, skip, block_ctrl );
    block_session.push();
  }
}

void database::check_free_memory( bool force_print, uint32_t current_block_num )
{
  uint64_t free_mem = get_free_memory();
  uint64_t max_mem = get_max_memory();
  const bool autoscale = _shared_file_full_threshold != 0 && _shared_file_scale_rate != 0;
  const uint64_t reserve = fc::uint128_to_uint64( ( uint128_t( HIVE_100_PERCENT - _shared_file_full_threshold ) * max_mem ) / HIVE_100_PERCENT );

  // The reserve has to be one free block, not just free memory in total: freed pool blocks fragment the free memory into
  // holes, and an index whose next pool block is bigger than every hole fails to allocate while plenty is free.
  // Replay applies blocks without undo, so the file has to grow before such an allocation, not after it fails.
  if( BOOST_UNLIKELY( autoscale && ( free_mem < reserve || !has_contiguous_free_memory( reserve ) ) ) )
  {
    uint64_t new_max = fc::uint128_to_uint64( uint128_t( max_mem * _shared_file_scale_rate ) / HIVE_100_PERCENT ) + max_mem;

    wlog( "Memory is almost full, increasing to ${mem}M (${free}M free, no free block of ${reserve}M)",
      ("mem", new_max / (1024*1024))("free", free_mem / (1024*1024))("reserve", reserve / (1024*1024)) );

    resize( new_max );

    uint32_t free_mb = uint32_t( get_free_memory() / (1024*1024) );
    wlog( "Free memory is now ${free}M", ("free", free_mb) );
    _last_free_gb_printed = free_mb / 1024;
  }
  else
  {
    uint32_t free_gb = uint32_t( free_mem / (1024*1024*1024) );
    if( BOOST_UNLIKELY( force_print || (free_gb < _last_free_gb_printed) || (free_gb > _last_free_gb_printed+1) ) )
    {
      ilog( "Free memory is now ${n}G. Current block number: ${block}", ("n", free_gb)("block",current_block_num) );
      _last_free_gb_printed = free_gb;
    }

    if( BOOST_UNLIKELY( free_gb == 0 ) )
    {
      uint32_t free_mb = uint32_t( free_mem / (1024*1024) );

  #ifdef IS_TEST_NET
    if( !disable_low_mem_warning )
  #endif
      if( free_mb <= 100 && head_block_num() % 10 == 0 )
        elog( "Free memory is now ${n}M. Increase shared file size immediately!" , ("n", free_mb) );
    }
  }
}

void database::_apply_block( const std::shared_ptr<full_block_type>& full_block, const block_flow_control* block_ctrl )
{
  const signed_block& block = full_block->get_block();
  const uint32_t block_num = full_block->get_block_num();
  block_notification note(full_block);

  try {
  notify_pre_apply_block( note );
  rc().reset_block_info();

  BOOST_SCOPE_EXIT( this_ )
  {
    this_->_currently_processing_block_id.reset();
  } BOOST_SCOPE_EXIT_END
  _currently_processing_block_id = full_block->get_block_id();

  uint32_t skip = get_node_skip_flags();
  _current_block_num    = block_num;
  _current_timestamp    = block.timestamp;
  _current_trx_in_block = 0;

  if( BOOST_UNLIKELY( block_num == 1 ) )
  {
    process_genesis_accounts();

    // For every existing before the head_block_time (genesis time), apply the hardfork
    // This allows the test net to launch with past hardforks and apply the next harfork when running

    uint32_t n;
    for( n=0; n<HIVE_NUM_HARDFORKS; n++ )
    {
      if( _hardfork_versions.times[n+1] > block.timestamp )
        break;
    }

    if( n > 0 )
    {
      ilog( "Processing ${n} genesis hardforks", ("n", n) );
      set_hardfork( n, true );
#ifdef IS_TEST_NET
      if( n < HIVE_NUM_HARDFORKS )
      {
        ilog( "Next hardfork scheduled for ${t} (current block timestamp ${c})",
          ( "t", _hardfork_versions.times[ n + 1 ] )( "c", block.timestamp ) );
      }
#endif

      const hardfork_property_object& hardfork_state = get_hardfork_property_object();
      FC_ASSERT( hardfork_state.current_hardfork_version == _hardfork_versions.versions[n], "Unexpected genesis hardfork state" );

      update_witness_hardfork_version_votes( _hardfork_versions.versions[n], _hardfork_versions.times[n] );
    }
  }

  if( !( skip & skip_merkle_check ) )
  {
    static const util::advanced_benchmark_dumper::counter merkle_check_counter( "block", "merkle check" );
    util::advanced_benchmark_dumper::measurement benchmark( _benchmark_dumper );

    auto merkle_root = full_block->get_merkle_root();

    try
    {
      FC_FINALIZABLE_ASSERT( block.transaction_merkle_root == merkle_root, "Merkle check failed",
                (block.transaction_merkle_root)(merkle_root)(block)("id", full_block->get_block_id()));
    }
    catch( fc::assert_exception& e )
    { //don't record & throw error if this is a block with a known bad merkle root
      const auto& merkle_map = get_shared_db_merkle();
      auto itr = merkle_map.find( block_num );
      if( itr == merkle_map.end() || itr->second != merkle_root )
      {
        FC_FINALIZE_ASSERT( e );
        throw e;
      }
    }

    benchmark.stop( merkle_check_counter );
  }

  const witness_object& signing_witness = validate_block_header(skip, full_block);

  const auto& gprops = get_dynamic_global_properties();
  uint32_t block_size = full_block->get_uncompressed_block().raw_size;
  if( has_hardfork( HIVE_HARDFORK_0_12 ) ) // block 1798604 was twice the allowed max due to megasized comment
    FC_ASSERT(block_size <= gprops.get_maximum_block_size(), "Block size is larger than voted on block size", (block_num)(block_size)("max",gprops.get_maximum_block_size()));

  if( block_size < HIVE_MIN_BLOCK_SIZE )
    elog("Block size is too small", (block_num)(block_size)("min", HIVE_MIN_BLOCK_SIZE));

  /// modify current witness so transaction evaluators can know who included the transaction,
  /// this is mostly for POW operations which must pay the current_witness
  modify( gprops, [&]( dynamic_global_property_object& dgp ){
    dgp.set_current_witness( block.witness );
  });

  /// parse witness version reporting and, since HF29, validate/reset the state stamp extension
  process_header_extensions( block );

  if( has_hardfork( HIVE_HARDFORK_0_5__54 ) ) // Cannot remove after hardfork
  {
    const auto& witness = get_witness( block.witness );
    const auto& hardfork_state = get_hardfork_property_object();
    FC_ASSERT(witness.running_version >= hardfork_state.current_hardfork_version,
              "Block produced by witness that is not running current hardfork",
              (witness)(block.witness)(hardfork_state));
  }

  for( const std::shared_ptr<full_transaction_type>& trx : full_block->get_full_transactions() )
  {
    /* We do not need to push the undo state for each transaction
      * because they either all apply and are valid or the
      * entire block fails to apply.  We only need an "undo" state
      * for transactions when validating broadcast transactions or
      * when building a block.
      */
    apply_transaction( trx, skip );
    ++_current_trx_in_block;
  }

  _current_trx_in_block = -1;
  _current_op_in_trx = 0;

  if( block_ctrl != nullptr )
  {
    FC_ASSERT( _currently_processing_block_id.value() == block_ctrl->get_full_block()->get_block_id(),
      "Wrong block control passed to the call" ); // block being processed and block in block_ctrl must be the same
    block_ctrl->on_end_of_transactions();
  }

  update_global_dynamic_data(block);
  update_signing_witness(signing_witness, block);

  uint32_t old_last_irreversible = get_last_irreversible_block_num();
  if( skip & skip_undo_block )
    set_last_irreversible_block_num( head_block_num() );
  else
    update_last_irreversible_block( std::optional<switch_forks_t>() );

  create_block_summary(full_block);
  clear_expired_transactions();
  clear_expired_orders();
  clear_expired_delegations();

  update_witness_schedule(*this);

  update_median_feed();
  update_virtual_supply(); //accommodate potentially new price

  clear_null_account_balance();
  consolidate_treasury_balance();
  process_funds();
  process_conversions();
  process_comment_cashout();
  process_vesting_withdrawals();
  process_savings_withdraws();
  process_subsidized_accounts();
  pay_liquidity_reward();
  update_virtual_supply(); //cover changes in HBD supply from above processes

  account_recovery_processing();
  expire_escrow_ratification();
  process_decline_voting_rights();
  process_proposals( note ); //new HBD converted here does not count towards limit
  process_delayed_voting( note );
  remove_expired_governance_votes();

  process_recurrent_transfers();

  rc().handle_expired_delegations();
  rc().finalize_block();

  process_hardforks();

  // notify observers that the block has been applied
  notify_post_apply_block( note );

  // This moves newly irreversible blocks from the fork db to the block log
  // and commits irreversible state to the database. This should always be the
  // last call of applying a block because it is the only thing that is not
  // reversible.
  migrate_irreversible_state(old_last_irreversible);

  _my->_last_pushed_block_number.store(gprops.get_head_block_number(), std::memory_order_release);
  _my->_last_pushed_block_time.store(gprops.get_head_block_time().sec_since_epoch(), std::memory_order_release);
} FC_CAPTURE_CALL_LOG_AND_RETHROW( std::bind( &database::notify_fail_apply_block, this, note ), (block_num) ) }

void database::process_genesis_accounts()
{
  /*
    This method is evaluated after processing all transactions,
    so parameters of vop notification (trx_in_block = -1)
    matches system pattern (vops generated by chain).

    Calling this method before processing transaction makes
    notifications simillar to theese produced by normal operations,
    which is invalid, because there is no such operation
    to refer (no access to genesis [0] block).
  */

  // create virtual operations for accounts created in genesis
  const int32_t trx_in_block_prev{ _current_trx_in_block };
  _current_trx_in_block = -1;
  const auto& account_idx = get_index< chain::account_index >().indices().get< chain::by_id >();
  std::for_each(
      account_idx.begin()
    , account_idx.end()
    , [&]( const account_object& obj ){
        push_virtual_operation( *this,
          account_created_operation( obj.get_name(), obj.get_name(), VEST_asset( 0 ), VEST_asset( 0 ) ) );
      }
  );
  _current_trx_in_block = trx_in_block_prev;
}

void database::update_median_feed()
{
try {
  if( (head_block_num() % HIVE_FEED_INTERVAL_BLOCKS) != 0 )
    return;

  auto now = head_block_time();
  const witness_schedule_object& wso = get_witness_schedule_object();
  vector<price> feeds; feeds.reserve( wso.num_scheduled_witnesses );
  for( int i = 0; i < wso.num_scheduled_witnesses; i++ )
  {
    const auto& wit = get_witness( wso.current_shuffled_witnesses[i] );
    if( has_hardfork( HIVE_HARDFORK_0_19__822 ) )
    {
      if( now < wit.get_last_hbd_exchange_update() + HIVE_MAX_FEED_AGE_SECONDS
        && !wit.get_hbd_exchange_rate().is_null() )
      {
        feeds.push_back( wit.get_hbd_exchange_rate() );
      }
    }
    else if( wit.get_last_hbd_exchange_update() < now + HIVE_MAX_FEED_AGE_SECONDS &&
        !wit.get_hbd_exchange_rate().is_null() )
    {
      feeds.push_back( wit.get_hbd_exchange_rate() );
    }
  }

  if( feeds.size() >= HIVE_MIN_FEEDS )
  {
    std::sort( feeds.begin(), feeds.end() );
    auto median_feed = feeds[feeds.size()/2];
    // note: sorting has to be made with use of price (and also witnesses need to store hbd_exchange_rate as price)
    // because before HF20 price could be reported in non-normalized way, that is, HIVE base and HBD quote; since
    // price compares symbols first, it makes a difference if we sort using originally reported prices vs the same
    // prices in normalized way; it was actually checked that there are exactly 21 cases between blocks 13'335'600 and
    // 13'362'000 when sorting normalized prices gives different result than sorting original ones; however it was also
    // checked that we can store price_history as normalized, because final value of current_median_history stays
    // the same whether we do it on original price or normalized; that was vital information that allowed for replacement
    // of price_history's use of price type with HBD_price that is always normalized
    modify( get_feed_history(), [&]( feed_history_object& fho )
    {
      fho.price_history.push_back( HBD_price( median_feed ) );
      size_t hive_feed_history_window = HIVE_FEED_HISTORY_WINDOW_PRE_HF_16;
      if( has_hardfork( HIVE_HARDFORK_0_16__551) )
        hive_feed_history_window = HIVE_FEED_HISTORY_WINDOW;

      if( fho.price_history.size() > hive_feed_history_window )
        fho.price_history.pop_front();

      if( fho.price_history.size() )
      {
        std::vector< HBD_price > copy( fho.price_history.begin(), fho.price_history.end() );
        std::sort( copy.begin(), copy.end() );
        fho.current_median_history = copy[copy.size()/2];
        fho.market_median_history = fho.current_median_history;
        fho.current_min_history = copy.front();
        fho.current_max_history = copy.back();

#ifdef IS_TEST_NET
        if( skip_price_feed_limit_check )
          return;
#endif
        if( has_hardfork( HIVE_HARDFORK_0_14__230 ) )
        {
          // This block limits the effective median price to force HBD to remain at or
          // below HIVE_HBD_HARD_LIMIT of the combined market cap of HIVE and HBD.
          // The reason is to prevent individual with a lot of HBD to use sharp decline
          // in HIVE price to make in-chain-but-out-of-market conversion to HIVE and take
          // over the blockchain
          //
          // For example (for 10% hard limit), if we have 500 HIVE and 100 HBD, the price is
          // limited to 900 HBD / 500 HIVE which works out to be $1.80. At this price, 500 HIVE
          // would be valued at 500 * $1.80 = $900. 100 HBD is by definition always $100,
          // so the combined market cap is $900 + $100 = $1000.
          //
          // Generalized formula:
          // With minimal price we want existing amount of HBD (X) to be HIVE_HBD_HARD_LIMIT (L) of
          // combined market cap (CMC), meaning the existing amount of HIVE (Y) has to be 100%-L of CMC.
          // X + Y*price = CMC, X = L*CMC, Y*price = (100%-L)*CMC
          // (100% - L)*CMC = (100% - L)*X/L = (100%/L - 1)*X therefore minimal price is
          // (100%/L - 1)*X HBD per Y HIVE
          // the above has one big problem - accuracy; f.e. with L = 30% the price will be the same
          // as for L = 33%; for better accuracy we can express the price as (100%-L)*X HBD per L*Y HIVE

          const auto& dgpo = get_dynamic_global_properties();
          auto hbd_supply = dgpo.get_current_hbd_supply();
          if( has_hardfork( HIVE_HARDFORK_1_25_HBD_HARD_CAP ) )
            hbd_supply -= get_treasury().get_hbd_balance();
          if( hbd_supply.amount > 0 )
          {
            uint16_t limit = HIVE_HBD_HARD_LIMIT_PRE_HF26;
            if( has_hardfork( HIVE_HARDFORK_1_26_HBD_HARD_CAP ) )
              limit = HIVE_HBD_HARD_LIMIT;
            static_assert( ( HIVE_HBD_HARD_LIMIT % HIVE_1_PERCENT ) == 0, "Hard cap has to be expressed in full percentage points" );
            limit /= HIVE_1_PERCENT; //ABW: this is just to have two more levels of magnitude bigger margin;
              //even without it we can still fit within 64bit value, even though numbers used here are pretty big
            HBD_price min_price( HBD_asset( ( HIVE_100_PERCENT/HIVE_1_PERCENT - limit ) * hbd_supply.amount ),
                                 HIVE_asset( limit * dgpo.get_current_supply().amount ) );

            if( min_price > fho.current_median_history )
            {
              push_virtual_operation( *this, system_warning_operation( FC_LOG_MESSAGE( warn,
                "HIVE price corrected upward due to ${limit}% HBD cutoff rule, from ${actual} to ${corrected}",
                ( "limit", limit )( "actual", fho.current_median_history )( "corrected", min_price ) ).get_message() ) );

              fho.current_median_history = min_price;
            }
            //should we also correct current_min_history? note that we MUST NOT change market_median_history
            if( min_price > fho.current_max_history )
              fho.current_max_history = min_price;
          }
        }
      }
    });
  }
} FC_CAPTURE_AND_RETHROW() }

void database::apply_transaction(const std::shared_ptr<full_transaction_type>& trx, uint32_t skip)
{
  detail::with_skip_flags( *this, skip, [&]() { _apply_transaction(trx); });
}

void database::validate_transaction(const std::shared_ptr<full_transaction_type>& full_transaction, uint32_t skip)
{
  const signed_transaction& trx = full_transaction->get_transaction();

  //Skip all manner of expiration and TaPoS checking if we're on block 1; It's impossible that the transaction is
  //expired, and TaPoS makes no sense as no blocks exist.
  if (BOOST_LIKELY(head_block_num() > 0))
  {
    fc::time_point_sec now = head_block_time();

    if( full_transaction->get_runtime_expiration() == fc::time_point_sec::min() )
    {
      if( has_hardfork( HIVE_HARDFORK_1_28_EXPIRATION_TIME ) )
      {
        HIVE_ASSERT(trx.expiration <= now + HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION, transaction_expiration_exception,
                    "", (trx.expiration)(now)("max_til_exp", HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION));

        full_transaction->set_runtime_expiration( std::min( trx.expiration, now + HIVE_MAX_TIME_UNTIL_EXPIRATION ) );
      }
      else
      {
        HIVE_ASSERT(trx.expiration <= now + HIVE_MAX_TIME_UNTIL_EXPIRATION, transaction_expiration_exception,
                    "", (trx.expiration)(now)("max_til_exp", HIVE_MAX_TIME_UNTIL_EXPIRATION));

        full_transaction->set_runtime_expiration( trx.expiration );
      }
    }

    // the hardfork check is needed, f.e. https://explore.openhive.network/transaction/3c1eae5754cc4f70cf0efb12f9e4f9671a8df2a0
    if (has_hardfork(HIVE_HARDFORK_0_9)) // Simple solution to pending trx bug when now == trx.expiration
      HIVE_ASSERT(now < full_transaction->get_runtime_expiration(), transaction_expiration_exception, "", (now)(full_transaction->get_runtime_expiration()));
    else
      HIVE_ASSERT(now <= full_transaction->get_runtime_expiration(), transaction_expiration_exception, "", (now)(full_transaction->get_runtime_expiration()));

    if (!(skip & skip_tapos_check))
    {
      static const util::advanced_benchmark_dumper::counter tapos_check_counter( "transaction", "tapos check" );
      util::advanced_benchmark_dumper::measurement benchmark( _benchmark_dumper );

      block_summary_object::id_type bsid(trx.ref_block_num);
      const auto& tapos_block_summary = get<block_summary_object>(bsid);
      //Verify TaPoS block summary has correct ID prefix, and that this block's time is not past the expiration
      HIVE_ASSERT(trx.ref_block_prefix == tapos_block_summary.block_id._hash[1], transaction_tapos_exception,
                  "", (trx.ref_block_prefix)("tapos_block_summary", tapos_block_summary.block_id._hash[1]));

      benchmark.stop( tapos_check_counter );
    }
  }

  if (!(skip & skip_validate)) /* issue #505 explains why this skip_flag is disabled */
  {
    if (_benchmark_dumper.is_enabled())
    {
      // NOTE: callback is not called when result of validation was already computed by blockchain_worker_thread_pool
      std::optional< util::advanced_benchmark_dumper::measurement > benchmark;
      full_transaction->validate([&](const operation& op, bool post) {
        if (!post)
        {
          benchmark.emplace( _benchmark_dumper );
        }
        else if( benchmark )
        {
          benchmark->stop( _my->_validate_benchmark_counters, op );
          benchmark.reset();
        }
      });
    }
    else
    {
      full_transaction->validate();
    }
  }

  if (!(skip & (skip_transaction_signatures | skip_authority_check)))
  {
    database_authority_getter authority_getters( *this );

    try
    {
      static const util::advanced_benchmark_dumper::counter verify_authority_counter( "transaction", "verify_authority" );
      util::advanced_benchmark_dumper::measurement benchmark( _benchmark_dumper );

      const flat_set<public_key_type>& signature_keys = full_transaction->get_signature_keys();
      const required_authorities_type& required_authorities = full_transaction->get_required_authorities();

      hive::protocol::verify_authority(has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ),
                                       has_hardfork( HIVE_HARDFORK_1_28_ALLOW_REDUNDANT_SIGNATURES ),
                                       required_authorities,
                                       signature_keys,
                                       authority_getters,
                                       HIVE_MAX_SIG_CHECK_DEPTH,
                                       has_hardfork(HIVE_HARDFORK_0_20) ? HIVE_MAX_AUTHORITY_MEMBERSHIP : 0,
                                       has_hardfork(HIVE_HARDFORK_0_20) ? HIVE_MAX_SIG_CHECK_ACCOUNTS : 0,
                                       false,
                                       flat_set<account_name_type>(),
                                       flat_set<account_name_type>(),
                                       flat_set<account_name_type>());

      benchmark.stop( verify_authority_counter, trx.signatures.size() );
    }
    catch( protocol::tx_missing_active_auth& e )
    {
      if( get_shared_db_merkle().find( head_block_num() + 1 ) == get_shared_db_merkle().end() )
      {
        FC_FINALIZE_ASSERT( e );
        throw;
      }
    }
    catch( fc::assert_exception& e )
    {
      FC_FINALIZE_ASSERT( e );
      throw;
    }
  }
}

void database::_apply_transaction(const std::shared_ptr<full_transaction_type>& full_transaction)
{ try {
  bool invalid_status_condition = (_current_tx_status == TX_STATUS_NONE);
  if( invalid_status_condition )
  {
    wlog( "Missing tx processing indicator" );
#ifdef USE_ALTERNATE_CHAIN_ID
    FC_ASSERT( not invalid_status_condition, "Missing tx processing indicator" );
#endif
    // make sure to call set_tx_status() with proper status when your call can lead here
  }

  transaction_notification note( full_transaction );
  BOOST_SCOPE_EXIT(this_) { this_->_current_trx_id = transaction_id_type(); } BOOST_SCOPE_EXIT_END
  _current_trx_id = full_transaction->get_transaction_id();
  const transaction_id_type& trx_id = full_transaction->get_transaction_id();

  uint32_t skip = get_node_skip_flags();

  if( !( skip & skip_transaction_dupe_check ) )
  {
    FC_ASSERT( !is_known_transaction( trx_id, true ), "Duplicate transaction check failed", ( trx_id ) );
  }

  const signed_transaction& trx = full_transaction->get_transaction();

  validate_transaction(full_transaction, skip);

  //Insert transaction into unique transactions database.
  if( !(skip & skip_transaction_dupe_check) )
  {
    static const util::advanced_benchmark_dumper::counter dupe_check_counter( "transaction", "dupe check" );
    util::advanced_benchmark_dumper::measurement benchmark( _benchmark_dumper );

    create<transaction_object>([&](transaction_object& transaction) {
      transaction.trx_id = trx_id;
      /// WARNING: here we have to use original expiration time (instead of runtime_expiration) since transaction is valid up to HIVE_MAX_TIME_UNTIL_SIGNATURE_EXPIRATION
      transaction.expiration = trx.expiration;
    });

    benchmark.stop( dupe_check_counter );
  }

  notify_pre_apply_transaction( note );
  rc().reset_tx_info( *full_transaction );

  //Finally process the operations
  _current_op_in_trx = 0;
  for (const auto& op : trx.operations)
  { try {
    _my->apply_operation(op);
    ++_current_op_in_trx;
  } FC_CAPTURE_AND_RETHROW( (op) ) }

  rc().finalize_transaction( *full_transaction.get() );
  notify_post_apply_transaction( note );

} FC_CAPTURE_AND_RETHROW( (full_transaction->get_transaction()) ) }


struct applied_operation_info_controller
{
  applied_operation_info_controller(const struct operation_notification** storage, const operation_notification& note) :
    _storage(storage)
    {
    *_storage = &note;
    }

  ~applied_operation_info_controller()
  {
    *_storage = nullptr;
  }

private:
  const struct operation_notification** _storage = nullptr;
};

void database_impl::apply_operation(const operation& op)
{
  operation_notification note = create_operation_notification( op );

  applied_operation_info_controller ctrlr(&_self._current_applied_operation_info, note);

  _self.notify_pre_apply_operation( note );

  // reactions to notifications on virtual operations emitted by evaluator are measured separately
  util::advanced_benchmark_dumper::measurement benchmark( _self._benchmark_dumper );

  if( _self.has_hardfork( HIVE_HARDFORK_0_20 ) )
    _self.rc().handle_operation_discount< operation >( op );

  {
    comments_handler::lookup_path_scope lookup_scope( get_evaluator_lookup_path( op ) );
    _evaluator_registry.get_evaluator( op ).apply( op );
  }

  benchmark.stop( _evaluator_benchmark_counters, op );

  _self.notify_post_apply_operation( note );
}

uint32_t database::schedule_next_flush_block( uint32_t block_num ) const
{
  // Pick the next flush block randomly inside the last tenth of the interval so that nodes
  // started together do not all flush on the same block.
  uint32_t lep = block_num + 1 + _flush_blocks * 9 / 10;
  uint32_t rep = block_num + 1 + _flush_blocks;

  uint32_t span = rep - lep;
  uint32_t x = lep;
  if( span > 0 )
  {
    // use time_point::now() as RNG source to pick block randomly between lep and rep
    uint64_t now = uint64_t( fc::time_point::now().time_since_epoch().count() );
    x += now % span;
  }
  return x;
}

void database::flush_to_all_storages( bool force_storage_flush )
{
  get_comments_handler().flush( force_storage_flush );

  chainbase::database::flush();

  notify_flush( force_storage_flush );

  // Cheap, heavily rate-limited sampling: descriptor usage grows silently between restarts
  // and the startup-only limit check cannot see it (issue #869).
  report_fd_usage_if_needed();
}

const witness_object& database::validate_block_header( uint32_t skip, const std::shared_ptr<full_block_type>& full_block )const
{ try {
  const signed_block_header& next_block_header = full_block->get_block_header();
  FC_ASSERT( head_block_id() == next_block_header.previous, "", ("head_block_id", head_block_id())("next.prev", next_block_header.previous) );
  FC_ASSERT( head_block_time() < next_block_header.timestamp, "", ("head_block_time", head_block_time())("next", next_block_header.timestamp)("blocknum", full_block->get_block_num()) );
  const witness_object& witness = get_witness( next_block_header.witness );

  if (!(skip & skip_witness_signature))
    FC_ASSERT(witness.signing_key == full_block->get_signing_key());

  if( !(skip&skip_witness_schedule_check) )
  {
    uint32_t slot_num = get_slot_at_time( next_block_header.timestamp );
    FC_ASSERT( slot_num > 0 );

    string scheduled_witness = get_scheduled_witness( slot_num );

    FC_ASSERT(witness.owner == scheduled_witness, "Witness produced block at wrong time",
              ("block witness", next_block_header.witness)(scheduled_witness)(slot_num));
  }

  return witness;
} FC_CAPTURE_AND_RETHROW() }

void database::create_block_summary(const std::shared_ptr<full_block_type>& full_block)
{ try {
  block_summary_object::id_type bsid( full_block->get_block_num() & 0xffff );
  modify( get< block_summary_object >( bsid ), [&](block_summary_object& p) {
      p.block_id = full_block->get_block_id();
  });
} FC_CAPTURE_AND_RETHROW() }

void database::update_global_dynamic_data( const signed_block& b )
{ try {
  const dynamic_global_property_object& _dgp = get_dynamic_global_properties();

  uint32_t missed_blocks = get_slot_at_time( b.timestamp );

  assert( missed_blocks != 0 );
  missed_blocks--;

#ifdef USE_ALTERNATE_CHAIN_ID
  // For non-mainnet configurations generation of virtual operations related to missed blocks
  // is optional and configurable, see comments to configuration::generate_missed_block_operations
  if( configuration_data.get_generate_missed_block_operations() )
#endif
  if( head_block_num() != 0 && missed_blocks != 0 )
  {
    auto start_time = fc::time_point::now();
    update_witness_missed_blocks( b.witness, missed_blocks );
    fc::microseconds loop_time = fc::time_point::now() - start_time;
    if( loop_time.count() > 1000000ll ) // Report delay longer than 1s.
      ilog("Missed blocks: ${missed_blocks}, time spent in loop: ${ms} ms (${us} us)",
        (missed_blocks)("ms", loop_time.count()/1000)("us", loop_time) );
  }

  _current_timestamp.reset();
  // dynamic global properties updating
  modify( _dgp, [&]( dynamic_global_property_object& dgp )
  {
    // This is constant time assuming 100% participation. It is O(B) otherwise (B = Num blocks between update)
    for( uint32_t i = 0; i < missed_blocks + 1; i++ )
    {
      dgp.set_participation_count( dgp.get_participation_count() - (fc::uint128_high_bits(dgp.get_recent_slots_filled()) & 0x8000000000000000ULL ? 1 : 0) );
      dgp.set_recent_slots_filled( ( dgp.get_recent_slots_filled() << 1 ) + ( i == 0 ? 1 : 0 ) );
      dgp.set_participation_count( dgp.get_participation_count() + ( i == 0 ? 1 : 0 ) );
    }

    // Following FC_ASSERT should never fail, as _currently_processing_block_id is always set by caller
    FC_ASSERT( _currently_processing_block_id.valid() );
    dgp.set_new_head_block( b.block_num(), *_currently_processing_block_id, b.timestamp );
    dgp.set_current_aslot( dgp.get_current_aslot() + missed_blocks+1 );
  } );

  if( !(get_node_skip_flags() & skip_undo_history_check) )
  {
    HIVE_ASSERT( _dgp.get_head_block_number() - get_last_irreversible_block_num() < HIVE_MAX_UNDO_HISTORY, undo_database_exception,
                 "The database does not have enough undo history to support a blockchain with so many missed blocks. "
                 "Please add a checkpoint if you would like to continue applying blocks beyond this point.",
                 ("irreversible_block_num", get_last_irreversible_block_num())("head", _dgp.get_head_block_number())
                 ("max_undo", HIVE_MAX_UNDO_HISTORY) );
  }
} FC_CAPTURE_AND_RETHROW() }

uint16_t database::calculate_HBD_percent()
{
  const auto& exchange_rate = get_hbd_price();
  if( exchange_rate.is_null() )
    return 0;

  const auto& dgpo = get_dynamic_global_properties();
  auto hbd_supply = dgpo.get_current_hbd_supply();
  auto virtual_supply = dgpo.get_virtual_supply();
  if( has_hardfork( HIVE_HARDFORK_1_24 ) )
  {
    // Removing the hbd in the treasury from the debt ratio calculations
    hbd_supply -= get_treasury().get_hbd_balance();
    if( hbd_supply.amount < 0 )
      hbd_supply = HBD_asset( 0 );
    virtual_supply = hbd_supply * exchange_rate + dgpo.get_current_supply();
  }

  auto hbd_as_hive = fc::uint128_t( ( hbd_supply * exchange_rate ).amount.value );
  hbd_as_hive *= HIVE_100_PERCENT;
  if( has_hardfork( HIVE_HARDFORK_0_21 ) )
    hbd_as_hive += virtual_supply.amount.value / 2; // added rounding
  return uint16_t( fc::uint128_to_uint64( hbd_as_hive / virtual_supply.amount.value ) );
}

void database::update_virtual_supply()
{ try {
  modify( get_dynamic_global_properties(), [&]( dynamic_global_property_object& dgp )
  {
    const auto& exchange_rate = get_hbd_price();
    //current_median_history was null until block 933600
    dgp.access_virtual_supply() = dgp.get_current_supply()
      + ( exchange_rate.is_null() ? HIVE_asset( 0 ) : dgp.get_current_hbd_supply() * exchange_rate );

    if( !exchange_rate.is_null() && has_hardfork( HIVE_HARDFORK_0_14__230 ) )
    {
      uint16_t percent_hbd = calculate_HBD_percent();

      if( percent_hbd >= dgp.get_hbd_stop_percent() )
        dgp.set_hbd_print_rate( 0 );
      else if( percent_hbd <= dgp.get_hbd_start_percent() )
        dgp.set_hbd_print_rate( HIVE_100_PERCENT );
      else
        dgp.set_hbd_print_rate( ( ( dgp.get_hbd_stop_percent() - percent_hbd ) * HIVE_100_PERCENT ) / ( dgp.get_hbd_stop_percent() - dgp.get_hbd_start_percent() ) );
    }
  });
} FC_CAPTURE_AND_RETHROW() }

const witness_schedule_object& database::get_witness_schedule_object_for_irreversibility() const
{
  if (has_hardfork(HIVE_HARDFORK_1_26_FUTURE_WITNESS_SCHEDULE))
    return get_future_witness_schedule_object();
  else
    return get_witness_schedule_object();
}

bool database::process_fast_confirm_transaction(const std::shared_ptr<full_transaction_type>& full_transaction,
  switch_forks_t sf)
{ try {
  // what needs neither a copy of the transaction nor a key comes first; the checks below are this node's own (a
  // fast-confirm never enters a block), so another node may decide differently without a split
  require_acceptable_fast_confirm_shape(*full_transaction);
  FC_ASSERT(has_hardfork(HIVE_HARDFORK_1_26_FAST_CONFIRMATION), "Fast confirmation transactions not valid until HF26");
  FC_ASSERT( is_fast_confirm_transaction(full_transaction), "Use chain_plugin::push_transaction for a transaction that is not a fast-confirm" );

  const witness_block_approve_operation& block_approve_op =
    full_transaction->get_transaction().operations.front().get<witness_block_approve_operation>();
  // dlog("Processing fast-confirm transaction from witness ${witness}", ("witness", block_approve_op.witness));

  // An approval that can't change anything is ignored before its signature is checked: one from a witness off the
  // schedule, one for a block already irreversible, or one not newer than the approval recorded for its witness
  const witness_schedule_object& wso_for_irreversibility = get_witness_schedule_object_for_irreversibility();
  bool witness_is_scheduled = std::any_of(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                          wso_for_irreversibility.current_shuffled_witnesses.begin() + wso_for_irreversibility.num_scheduled_witnesses,
                                          [&](const account_name_type& witness_account_name) {
                                            return block_approve_op.witness == get_witness(witness_account_name).owner;
                                          });
  if (!witness_is_scheduled)
  {
    ilog("Received a fast-confirm from witness ${witness} who is not on the schedule, ignoring", ("witness", block_approve_op.witness));
    return false;
  }

  const uint32_t new_approved_block_number = block_header::num_from_id( block_approve_op.block_id );
  if (new_approved_block_number <= get_last_irreversible_block_num())
  {
    dlog("Received a fast-confirm from witness ${witness} for block #${new_approved_block_number}, which is already irreversible, ignoring",
         ("witness", block_approve_op.witness)(new_approved_block_number));
    return false;
  }
  // An approval is counted only for a block this node holds.  One for a block it doesn't hold is kept only if the
  // block can be just about to arrive (a few blocks above our head); any other is refused, so it is neither stored,
  // where it would stand for the witness's vote until the last irreversible block passes its number, nor relayed.
  constexpr uint32_t max_blocks_ahead_of_unknown_approved_block = 3;
  if (new_approved_block_number > head_block_num() + max_blocks_ahead_of_unknown_approved_block)
    FC_ASSERT(_block_writer->get_block_reader().is_known_block(block_approve_op.block_id),
              "Fast-confirm from witness ${witness} for block #${new_approved_block_number}, which this node doesn't have, "
              "more than ${max_blocks_ahead_of_unknown_approved_block} blocks above its head #${head}",
              ("witness", block_approve_op.witness)(new_approved_block_number)(max_blocks_ahead_of_unknown_approved_block)
              ("head", head_block_num()));
  if (auto iter = _my->_last_fast_approved_block_by_witness.find(block_approve_op.witness);
      iter != _my->_last_fast_approved_block_by_witness.end())
  {
    const uint32_t previous_approved_block_number = block_header::num_from_id(iter->second);
    if (new_approved_block_number <= previous_approved_block_number)
    {
      ilog("Received a fast-confirm from witness ${witness} for block #${new_approved_block_number}, "
           "but we already have a fast-confirm for a block #${previous_approved_block_number} which is at least as new, ignoring",
           ("witness", block_approve_op.witness)
           (previous_approved_block_number)(new_approved_block_number));
      return false;
    }
  }

  // fast-confirm transactions are processed outside of the normal transaction processing flow,
  // so we need to explicitly call validation here.
  // Skip the tapos check for these transactions -- a witness could be on a different fork from
  // ours (so their tapos would reference a block not in our chain), but we still want to know.
  // If we have that block in our fork database and a supermajority of witnesses approve it, we
  // want to try to switch to it.
  validate_transaction(full_transaction, skip_tapos_check);

  _my->_last_fast_approved_block_by_witness[block_approve_op.witness] = block_approve_op.block_id;
  dlog("Accepted fast-confirm from witness ${witness} for block #${new_approved_block_number} (${id})", ("witness", block_approve_op.witness)
       (new_approved_block_number)("id", block_approve_op.block_id));
  // ddump((_my->_last_fast_approved_block_by_witness));

  uint32_t old_last_irreversible_block = update_last_irreversible_block( std::optional<switch_forks_t>( sf ) );

  migrate_irreversible_state(old_last_irreversible_block);
  return true;
} FC_CAPTURE_AND_RETHROW() }

uint32_t database::update_last_irreversible_block( std::optional<switch_forks_t> sf )
{ try {
  uint32_t old_last_irreversible = get_last_irreversible_block_num();
  /**
    * Prior to voting taking over, we must be more conservative...
    */
  if (head_block_num() < HIVE_START_MINER_VOTING_BLOCK)
  {
    if (head_block_num() > HIVE_MAX_WITNESSES)
    {
      uint32_t new_last_irreversible_block_num = head_block_num() - HIVE_MAX_WITNESSES;

      if (new_last_irreversible_block_num > get_last_irreversible_block_num())
        set_last_irreversible_block_num(new_last_irreversible_block_num);
    }
    return old_last_irreversible;
  }

  uint32_t head_block_number = head_block_num();
  if (old_last_irreversible == head_block_number)
  {
    //dlog("Head-block is already irreversible, nothing to do");
    return old_last_irreversible;
  }
  // ddump((head_block_number)(old_last_irreversible));

  // we'll need to know who the current scheduled witnesses are, because their opinions are
  // the only ones that matter
  std::vector<const witness_object*> scheduled_witness_objects;
  const witness_schedule_object& wso_for_irreversibility = get_witness_schedule_object_for_irreversibility();
  std::transform(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                 wso_for_irreversibility.current_shuffled_witnesses.begin() + wso_for_irreversibility.num_scheduled_witnesses,
                 std::back_inserter(scheduled_witness_objects),
                 [&](const account_name_type& witness_account_name) {
                   return &get_witness(witness_account_name);
                 });

  const size_t offset = (HIVE_100_PERCENT - HIVE_IRREVERSIBLE_THRESHOLD) * scheduled_witness_objects.size() / HIVE_100_PERCENT;

  if (get_node_skip_flags() & skip_block_log)
  {
    // if we're doing a replay where we're not pushing blocks to the fork_db, use the old algorithm to compute last_irreversible
    // because the new algorithm requires the fork_db to have the blocks
    std::nth_element(scheduled_witness_objects.begin(), scheduled_witness_objects.begin() + offset, scheduled_witness_objects.end(),
                     [](const witness_object* a, const witness_object* b) { return a->last_confirmed_block_num < b->last_confirmed_block_num; });
    uint32_t new_last_irreversible_block_num = scheduled_witness_objects[offset]->last_confirmed_block_num;
    if (new_last_irreversible_block_num > old_last_irreversible)
      set_last_irreversible_block_num(new_last_irreversible_block_num);
    return old_last_irreversible;
  }

  // the forkdb is active, so we can use the new algorithm.  Start by getting a list of witnesses by name
  std::set<account_name_type> scheduled_witnesses;
  std::transform(scheduled_witness_objects.begin(), scheduled_witness_objects.end(),
                 std::inserter(scheduled_witnesses, scheduled_witnesses.end()),
                 [&](const witness_object* witness_obj) {
                   return witness_obj->owner;
                 });
  const unsigned witnesses_required_for_irreversiblity = scheduled_witnesses.size() - offset;
  auto new_lib_info =
    _block_writer->find_new_last_irreversible_block(  scheduled_witness_objects,
                                                      _my->_last_fast_approved_block_by_witness,
                                                      witnesses_required_for_irreversiblity,
                                                      old_last_irreversible );
  if( not new_lib_info )
  {
    return old_last_irreversible;
  }

  if (new_lib_info->found_on_another_fork)
  {
    // we found a new last irreversible block on another fork
    if (new_lib_info->new_head_block->get_block_num() < head_block_num())
    {
      // we need to switch to the fork containing our new last irreversible block candidate, but
      // that fork is shorter than our current head block, so our head block number would decrease
      // as a result.  There may be other places in the code that assume the head block number
      // never decreases.  Since we're not sure, just postpone the fork switch until we get
      // enough blocks on the candidate fork to at least equal our current head block
      return old_last_irreversible;
    }

    if( sf )
    {
      std::optional<uint32_t> return_value = (*sf)( new_lib_info->new_head_block, old_last_irreversible );
      if( return_value )
        return *return_value;
    }
    else
    {
      // we shouldn't ever trigger a fork switch when this function is called near the end of
      // _apply_block().  If it ever happens, we'll just delay the fork switch until the next
      // time we get a new block or a fast-confirm operation.
      return old_last_irreversible;
    }
  }

  // don't set last_irreversible_block to a block not yet processed (could happen during a fork switch)
  set_last_irreversible_block_num(std::min(new_lib_info->new_last_irreversible_block_num, head_block_num()));

  // clean up any fast-confirms that are no longer relevant to reversible blocks
  for (auto iter = _my->_last_fast_approved_block_by_witness.begin(); iter != _my->_last_fast_approved_block_by_witness.end();)
    if (block_header::num_from_id(iter->second) <= get_last_irreversible_block_num())
      iter = _my->_last_fast_approved_block_by_witness.erase(iter);
    else
      ++iter;

  return old_last_irreversible;
} FC_CAPTURE_AND_RETHROW() }

void database::migrate_irreversible_state(uint32_t old_last_irreversible)
{
  auto new_last_irreversible = get_last_irreversible_block_num();
  // This method should happen atomically. We cannot prevent unclean shutdown in the middle
  // of the call, but all side effects happen at the end to minimize the chance that state
  // invariants will be violated.
  try
  {
    _block_writer->store_block( new_last_irreversible, head_block_num() );

    // This deletes undo state (when present)
    commit( new_last_irreversible );

    if( old_last_irreversible < new_last_irreversible )
    {
      //ilog("Updating last irreversible block to: ${b}. Old last irreversible was: ${ob}.",
      //  ("b", new_last_irreversible)("ob", old_last_irreversible));

      get_comments_handler().on_irreversible_block( new_last_irreversible );

      //ABW: notifying one by one seems like a potential waste - notification receiver can't optimize its work
      for (uint32_t i = old_last_irreversible + 1; i <= new_last_irreversible; ++i)
        notify_irreversible_block(i);
    }

  }
  FC_CAPTURE_CALL_LOG_AND_RETHROW( [this]()
  {
    elog( "An error occurred during migrating an irreversible state. The node will be closed." );
    theApp.generate_interrupt_request();
  }, ( new_last_irreversible )( old_last_irreversible ) )
}


void database::clear_expired_transactions()
{
  //Look for expired transactions in the deduplication list, and remove them.
  //Transactions must have expired by at least two forking windows in order to be removed.
  auto& transaction_idx = get_index< transaction_index >();
  const auto& dedupe_index = transaction_idx.indices().get< by_expiration >();
  while( ( !dedupe_index.empty() ) && ( head_block_time() > dedupe_index.begin()->expiration ) )
    remove( *dedupe_index.begin() );
}

void database::clear_expired_delegations()
{
  auto now = head_block_time();
  const auto& delegations_by_exp = get_index< vesting_delegation_expiration_index, by_expiration >();
  auto itr = delegations_by_exp.begin();
  const auto& gpo = get_dynamic_global_properties();

  while( itr != delegations_by_exp.end() && itr->get_expiration_time() < now )
  {
    auto& delegator = get_account( itr->get_delegator() );
    operation vop = return_vesting_delegation_operation( delegator.get_name(), itr->get_vesting() );
    try{
    pre_push_virtual_operation( *this, vop );

    if( has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().regenerate_rc_mana( delegator, now );
    modify( delegator, [&]( account_object& a )
    {
      if( has_hardfork( HIVE_HARDFORK_0_20 ) )
        util::update_manabar( gpo, a, itr->get_vesting().amount.value, has_hardfork( HIVE_HARDFORK_1_29_DOWNVOTE_MANA_OVERFLOW ) );
      a.access_delegated_vesting() -= itr->get_vesting();
    } );
    if( has_hardfork( HIVE_HARDFORK_0_20 ) )
      rc().update_account_after_vest_change( delegator, now );

    post_push_virtual_operation( *this, vop );

    remove( *itr );
    itr = delegations_by_exp.begin();
  } FC_CAPTURE_AND_RETHROW( (vop) ) }
}

void database::adjust_balance( const account_object& a, temp_balance& any_balance, const asset& delta )
{
  if( delta.symbol.asset_num == HIVE_ASSET_NUM_HIVE )
  {
    HIVE_asset hive_delta( delta );
    temp_HIVE_balance hive;
    hive.transfer_from( any_balance );
    adjust_balance( a, hive, hive_delta );
    hive.transfer_to( any_balance );
  }
  else
  {
    FC_ASSERT( ( delta.symbol.asset_num == HIVE_ASSET_NUM_HBD ) && "liquid", "invalid symbol" );
    HBD_asset hbd_delta( delta );
    temp_HBD_balance hbd;
    hbd.transfer_from( any_balance );
    adjust_balance( a, hbd, hbd_delta );
    hbd.transfer_to( any_balance );
  }
}

void database::adjust_balance( const account_object& a, temp_HIVE_balance& hive_balance, const HIVE_asset& delta )
{
  if( delta.amount < 0 )
  {
    HIVE_CHAIN_BALANCE_ASSERT( a.get_hive_balance() >= -delta, a.get_name(),
      "Account ${acc} does not have sufficient funds for balance adjustment. Required: ${r}, Available: ${a}",
        ("acc", a.get_name())("r", delta)("a", a.get_hive_balance()) );
  }

  const bool trace_balance_change = false; //a.get_name() == "X";

  modify( a, [&]( account_object& acnt )
  {
    auto b = acnt.get_hive_balance();
    acnt.access_hive_balance().transfer_from( hive_balance, delta );
    if( trace_balance_change )
    {
      std::string op_context;
      if( _current_applied_operation_info != nullptr )
        op_context = fc::json::to_string( _current_applied_operation_info->op );
      else
        op_context = "No operation context";
      ilog("${a} HIVE balance changed to ${nb} (previous: ${b} ) at block: ${block}. Operation context: ${c}", ("a", a.get_name())("b", b.amount)("nb", acnt.get_hive_balance().amount)("block", _current_block_num)("c", op_context));
    }
  } );
}

void database::adjust_balance( const account_object& a, temp_HBD_balance& hbd_balance, const HBD_asset& delta )
{
  if( delta.amount < 0 )
  {
    HIVE_CHAIN_BALANCE_ASSERT( a.get_hbd_balance() >= -delta, a.get_name(),
      "Account ${acc} does not have sufficient funds for balance adjustment. Required: ${r}, Available: ${a}",
        ("acc", a.get_name())("r", delta)("a", a.get_hbd_balance()) );
  }

  const bool trace_balance_change = false; //a.get_name() == "X";

  modify( a, [&]( account_object& acnt )
  {
    auto _delta = delta; // copy original value in case account's hbd balance and delta are the same object
    /// Starting from HF 25 HBD interest will be paid only from saving balance.
    if( has_hardfork(HIVE_HARDFORK_1_25) == false && a.hbd_seconds_last_update != head_block_time() )
    {
      const auto& dgpo = get_dynamic_global_properties();
      const auto _head_block_time = head_block_time();
      const bool update_hdb_balance = (_head_block_time - a.hbd_last_interest_payment).to_seconds() > HIVE_HBD_INTEREST_COMPOUND_INTERVAL_SEC;
      const auto interest = hive::protocol::hbd_interest::evaluate_hbd_interest( &acnt.hbd_seconds, _head_block_time, a.get_hbd_balance(), a.hbd_seconds_last_update,
        dgpo.get_hbd_interest_rate(), update_hdb_balance );
      acnt.hbd_seconds_last_update = _head_block_time;

      if( acnt.hbd_seconds > 0 && update_hdb_balance )
      {
        HBD_asset interest_to_pay( fc::uint128_to_uint64( interest ) );
        temp_HBD_balance interest_balance;
        // nested modify is safe here, because two separate multiindexes are modified
        modify( dgpo, [&]( dynamic_global_property_object& props )
        {
          interest_balance = props.issue_HBD( interest_to_pay, get_hbd_price() );
        } );
        acnt.access_hbd_balance().transfer_from( interest_balance );
        acnt.hbd_seconds = 0;
        acnt.hbd_last_interest_payment = _head_block_time;

        if( interest > 0 )
          push_virtual_operation( *this, interest_operation( a.get_name(), interest_to_pay, true ) );
      }
    }

    auto b = acnt.get_hbd_balance();
    acnt.access_hbd_balance().transfer_from( hbd_balance, _delta );
    if( trace_balance_change )
    {
      std::string op_context;
      if( _current_applied_operation_info != nullptr )
        op_context = fc::json::to_string( _current_applied_operation_info->op );
      else
        op_context = "No operation context";
      ilog("${a} HBD balance changed to ${nb} (previous: ${b} ) at block: ${block}. Operation context: ${c}", ("a", a.get_name())("b", b.amount)("nb", acnt.get_hbd_balance().amount)("block", _current_block_num)("c", op_context));
    }
  } );
}

void database::adjust_savings_balance( const account_object& a, temp_balance& any_balance, const asset& delta )
{
  if( delta.symbol.asset_num == HIVE_ASSET_NUM_HIVE )
  {
    HIVE_asset hive_delta( delta );
    temp_HIVE_balance hive;
    hive.transfer_from( any_balance );
    adjust_savings_balance( a, hive, hive_delta );
    hive.transfer_to( any_balance );
  }
  else
  {
    FC_ASSERT( ( delta.symbol.asset_num == HIVE_ASSET_NUM_HBD ) && "savings", "invalid symbol" );
    HBD_asset hbd_delta( delta );
    temp_HBD_balance hbd;
    hbd.transfer_from( any_balance );
    adjust_savings_balance( a, hbd, hbd_delta );
    hbd.transfer_to( any_balance );
  }
}

void database::adjust_savings_balance( const account_object& a, temp_HIVE_balance& hive_balance, const HIVE_asset& delta )
{
  modify( a, [&]( account_object& acnt )
  {
    acnt.access_hive_savings().transfer_from( hive_balance, delta );
  } );
}

void database::adjust_savings_balance( const account_object& a, temp_HBD_balance& hbd_balance, const HBD_asset& delta )
{
  modify( a, [&]( account_object& acnt )
  {
    auto _delta = delta; // copy original value in case savings hbd balance and delta are the same object
    if( a.savings_hbd_seconds_last_update != head_block_time() )
    {
      const auto& dgpo = get_dynamic_global_properties();
      const auto _head_block_time = head_block_time();
      const bool update_savings_hdb_balance = (_head_block_time - a.savings_hbd_last_interest_payment).to_seconds() > HIVE_HBD_INTEREST_COMPOUND_INTERVAL_SEC;
      const auto interest = hive::protocol::hbd_interest::evaluate_hbd_interest( &acnt.savings_hbd_seconds, _head_block_time, a.get_hbd_savings(), a.savings_hbd_seconds_last_update,
        dgpo.get_hbd_interest_rate(), update_savings_hdb_balance );
      acnt.savings_hbd_seconds_last_update = _head_block_time;

      if( acnt.savings_hbd_seconds > 0 && update_savings_hdb_balance )
      {
        HBD_asset interest_to_pay( fc::uint128_to_uint64( interest ) );
        temp_HBD_balance interest_balance;
        // nested modify is safe here, because two separate multiindexes are modified
        modify( dgpo, [&]( dynamic_global_property_object& props )
        {
          interest_balance = props.issue_HBD( interest_to_pay, get_hbd_price() );
        } );
        acnt.access_hbd_savings().transfer_from( interest_balance );
        acnt.savings_hbd_seconds = 0;
        acnt.savings_hbd_last_interest_payment = _head_block_time;

        if( interest > 0 )
          push_virtual_operation( *this, interest_operation( a.get_name(), interest_to_pay, false ) );
      }
    }
    acnt.access_hbd_savings().transfer_from( hbd_balance, _delta );
  } );
}

void database::adjust_reward_balance( const account_object& a, temp_HIVE_balance& hive_balance, const HIVE_asset& value_delta )
{
  modify( a, [&]( account_object& acnt )
  {
    acnt.access_hive_rewards().transfer_from( hive_balance, value_delta );
  } );
}

void database::adjust_reward_balance( const account_object& a, temp_HBD_balance& hbd_balance, const HBD_asset& value_delta )
{
  modify( a, [&]( account_object& acnt )
  {
    acnt.access_hbd_rewards().transfer_from( hbd_balance, value_delta );
  } );
}

temp_HIVE_balance database::issue_mining_reward( const HIVE_asset& reward )
{
  temp_HIVE_balance new_hive;
  const auto& props = get_dynamic_global_properties();
  bool adjust_vesting = reward.amount > 0 && props.get_head_block_number() >= HIVE_BLOCKS_PER_DAY * 7;

  modify( props, [&]( dynamic_global_property_object& props )
  {
    HIVE_asset new_vesting( adjust_vesting ? reward.amount * 9 : 0 );
    new_hive = props.issue_HIVE( reward + new_vesting );
    props.access_total_vesting_fund_hive().transfer_from( new_hive, new_vesting );
  } );

  return new_hive;
}

asset database::get_balance( const account_object& a, asset_symbol_type symbol )const
{
  if( symbol.asset_num == HIVE_ASSET_NUM_HIVE )
  {
    return a.get_hive_balance().to_asset();
  }
  else
  {
    FC_ASSERT( symbol.asset_num == HIVE_ASSET_NUM_HBD, "Invalid symbol: ${s}", ("s", symbol) );
    return a.get_hbd_balance().to_asset();
  }
}

asset database::get_savings_balance( const account_object& a, asset_symbol_type symbol )const
{
  if( symbol.asset_num == HIVE_ASSET_NUM_HIVE )
  {
    return a.get_hive_savings().to_asset();
  }
  else
  {
    FC_ASSERT( symbol.asset_num == HIVE_ASSET_NUM_HBD && "invalid symbol" );
    return a.get_hbd_savings().to_asset();
  }
}


/**
  * Verifies all supply invariantes check out
  */
void database::validate_invariants()const
{
  try
  {
    const auto& account_idx = get_index< account_index, by_name >();
    HIVE_asset total_supply;
    HBD_asset total_hbd;
    VEST_asset total_vesting;
    VEST_asset total_reward_vesting;
    HIVE_asset pending_vesting_hive;
    share_type total_vsf_votes = share_type( 0 );
    ushare_type total_delayed_votes = ushare_type( 0 );

    uint64_t witness_no = 0;
    uint64_t account_no = 0;
    uint64_t convert_no = 0;
    uint64_t collateralized_convert_no = 0;
    uint64_t order_no = 0;
    uint64_t escrow_no = 0;
    uint64_t withdrawal_no = 0;
    uint64_t reward_fund_no = 0;

    auto& gpo = get_dynamic_global_properties();

    /// verify no witness has too many votes
    witness_no = validate_witness_votes_invariant();

    for( auto itr = account_idx.begin(); itr != account_idx.end(); ++itr )
    {
      total_supply += itr->get_hive_balance();
      total_supply += itr->get_hive_savings();
      total_supply += itr->get_hive_rewards();
      total_hbd += itr->get_hbd_balance();
      total_hbd += itr->get_hbd_savings();
      total_hbd += itr->get_hbd_rewards();
      total_vesting += itr->get_vesting();
      total_reward_vesting += itr->get_vest_rewards();
      pending_vesting_hive += itr->get_vest_rewards_as_hive();
      total_vsf_votes += ( !itr->has_proxy() ?
                      itr->get_governance_vote_power() :
                      ( HIVE_MAX_PROXY_RECURSION_DEPTH > 0 ?
                          itr->proxied_vsf_votes[HIVE_MAX_PROXY_RECURSION_DEPTH - 1] :
                          itr->get_direct_governance_vote_power() ) );
      total_delayed_votes += itr->sum_delayed_votes;
      ushare_type sum_delayed_votes{ 0ul };
      for( auto& dv : itr->delayed_votes )
        sum_delayed_votes += dv.val;
      FC_ASSERT( sum_delayed_votes == itr->sum_delayed_votes, "", ("sum_delayed_votes",sum_delayed_votes)("itr->sum_delayed_votes",itr->sum_delayed_votes) );
      FC_ASSERT( sum_delayed_votes.value <= itr->get_vesting().amount, "", ("sum_delayed_votes",sum_delayed_votes)("itr->vesting_shares.amount",itr->get_vesting().amount)("account",itr->get_name()) );
      ++account_no;
    }

    get_convert_request_totals( total_supply, total_hbd, collateralized_convert_no, convert_no );
    get_limit_order_totals( total_supply, total_hbd, order_no );
    get_escrow_totals( total_supply, total_hbd, escrow_no );
    get_savings_withdraw_totals( total_supply, total_hbd, withdrawal_no );

    const auto& reward_idx = get_index< reward_fund_index, by_id >();

    for( auto itr = reward_idx.begin(); itr != reward_idx.end(); ++itr )
    {
      total_supply += itr->get_reward_balance();
      ++reward_fund_no;
    }

    total_supply += gpo.get_total_vesting_fund_hive() + gpo.get_pending_rewarded_vesting_hive();

    FC_ASSERT( gpo.get_current_supply() == total_supply, "", ("gpo.current_supply",gpo.get_current_supply())("total_supply",total_supply) );
    FC_ASSERT( gpo.get_current_hbd_supply() == total_hbd, "", ("gpo.current_hbd_supply",gpo.get_current_hbd_supply())("total_hbd",total_hbd) );
    FC_ASSERT( gpo.get_total_vesting_shares() == total_vesting, "", ("gpo.total_vesting_shares",gpo.get_total_vesting_shares())("total_vesting",total_vesting) );
    FC_ASSERT( gpo.get_pending_rewarded_vesting_shares() == total_reward_vesting, "", ("gpo.pending_rewarded_vesting_shares",gpo.get_pending_rewarded_vesting_shares())("total_reward_vesting",total_reward_vesting) );
    FC_ASSERT( gpo.get_total_vesting_shares().amount == total_vsf_votes + total_delayed_votes.value, "", ("total_vesting_shares",gpo.get_total_vesting_shares())("total_vsf_votes + total_delayed_votes",total_vsf_votes + total_delayed_votes.value) );
    FC_ASSERT( gpo.get_pending_rewarded_vesting_hive() == pending_vesting_hive, "", ("pending_rewarded_vesting_hive",gpo.get_pending_rewarded_vesting_hive())("pending_vesting_hive", pending_vesting_hive));

    FC_ASSERT( gpo.get_virtual_supply() >= gpo.get_current_supply() );
    const auto& exchange_rate = get_hbd_price();
    if ( !exchange_rate.is_null() )
    {
      FC_ASSERT( gpo.get_current_hbd_supply()* exchange_rate + gpo.get_current_supply()
        == gpo.get_virtual_supply(), "", ("gpo.current_hbd_supply",gpo.get_current_hbd_supply())("get_hbd_price()",exchange_rate)("gpo.current_supply",gpo.get_current_supply())("gpo.virtual_supply",gpo.get_virtual_supply()) );
    }

    ilog( "validate_invariants @${b}:", ( "b", head_block_num() ) );
    ilog( "successful scan of ${p} witnesses, ${a} accounts, ${c} convert requests, ${cc} collateralized convert requests, ${o} limit orders, ${e} escrow transfers, ${w} saving withdrawals and ${r} reward funds.",
      ( "p", witness_no )( "a", account_no )( "c", convert_no )( "cc", collateralized_convert_no )( "o", order_no )( "e", escrow_no )( "w", withdrawal_no )( "r", reward_fund_no ) );
    ilog( "HIVE supply: ${h}", ( "h", gpo.get_current_supply().amount.value ) );
    ilog( "HBD supply: ${s} ( including ${i} initial )", ( "s", gpo.get_current_hbd_supply().amount.value )( "i", gpo.get_initial_hbd_supply().amount.value ) );
    ilog( "virtual supply (HIVE): ${w}", ( "w", gpo.get_virtual_supply().amount.value ) );
    ilog( "VESTS: ${v} ( + ${p} pending ) worth (HIVE): ${x} ( + ${y} )", ( "v", gpo.get_total_vesting_shares().amount.value )( "p", gpo.get_pending_rewarded_vesting_shares().amount.value )( "x", gpo.get_total_vesting_fund_hive().amount.value )( "y", gpo.get_pending_rewarded_vesting_hive().amount.value ) );
  }
  FC_CAPTURE_LOG_AND_RETHROW( (head_block_num()) );
}

void database::remove_expired_governance_votes()
{
  if (!has_hardfork(HIVE_HARDFORK_1_25))
    return;

  const auto& accounts = get_index<account_index, by_governance_vote_expiration_ts>();
  auto acc_it = accounts.begin();
  time_point_sec first_expiring = acc_it->get_governance_vote_expiration_ts();
  time_point_sec now = head_block_time();

  if( first_expiring > now )
    return;

  const auto& proposal_votes = get_index< proposal_vote_index, by_voter_proposal >();
  remove_guard obj_perf( get_remove_threshold() );

  while( acc_it != accounts.end() && acc_it->get_governance_vote_expiration_ts() <= now )
  {
    const auto& account = *acc_it;
    ++acc_it;

    if( dhf_helper::remove_proposal_votes( account, proposal_votes, *this, obj_perf ) )
    {
      nullify_proxied_witness_votes( account );
      clear_witness_votes( account );

      if( account.has_proxy() )
        push_virtual_operation( *this, proxy_cleared_operation( account.get_name(), get_account( account.get_proxy() ).get_name()) );

      modify( account, [&]( account_object& a )
      {
        a.clear_proxy();
        a.set_governance_vote_expired();
      } );
      push_virtual_operation( *this, expired_account_notification_operation( account.get_name() ) );
    }
    else
    {
      ilog("Threshold exceeded while processing account ${account} with expired governance vote.",
        ("account", account.get_name())); // to be continued in next block
      break;
    }
  }
}

void database::set_block_writer( block_write_i* writer )
{
  _block_writer = writer;
}

database::node_status_t database::get_node_status()
{
  node_status_t result;
  result.last_processed_block_num = _my->_last_pushed_block_number.load(std::memory_order_consume);
  result.last_processed_block_time = fc::time_point_sec(_my->_last_pushed_block_time.load(std::memory_order_consume));
  return result;
}

} } //hive::chain

