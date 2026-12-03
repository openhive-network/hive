#include <hive/chain/hive_fwd.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/irreversible_block_data.hpp>
#include <hive/chain/external_storage/comments_handler.hpp>
#include <hive/chain/notifications.hpp>
#include <hive/chain/rc/rc_utility.hpp>
#include <hive/chain/hive_evaluator.hpp>
#include <hive/chain/evaluator_registry.hpp>
#include <hive/chain/custom_operation_interpreter.hpp>
#include <hive/chain/witness_schedule.hpp>
#include <hive/chain/detail/state/account_object_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/state_stamp_data_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>

#include <hive/chain/util/rd_setup.hpp>
#include <hive/chain/util/state_checker_tools.hpp>

#include <hive/protocol/get_config.hpp>

#include <appbase/plugin.hpp>

#include <boost/scope_exit.hpp>

#include "database_impl.hpp"

namespace hive { namespace chain {

void database::initialize_evaluators()
{
  register_social_evaluators( _my->_evaluator_registry );
  register_transfer_evaluators( _my->_evaluator_registry );
  register_account_evaluators( _my->_evaluator_registry );
  register_witness_evaluators( _my->_evaluator_registry );
  register_dhf_evaluators( _my->_evaluator_registry );
  register_rc_evaluators( _my->_evaluator_registry );

  rc().initialize_evaluators();
}


void database::register_custom_operation_interpreter( std::shared_ptr< custom_operation_interpreter > interpreter )
{
  FC_ASSERT( interpreter );
  bool inserted = _custom_operation_interpreters.emplace( interpreter->get_custom_id(), interpreter ).second;
  // This assert triggering means we're mis-configured (multiple registrations of custom JSON evaluator for same ID)
  FC_ASSERT( inserted );
}

std::shared_ptr< custom_operation_interpreter > database::get_custom_json_evaluator( const custom_id_type& id )
{
  auto it = _custom_operation_interpreters.find( id );
  if( it != _custom_operation_interpreters.end() )
    return it->second;
  return std::shared_ptr< custom_operation_interpreter >();
}

void initialize_core_indexes( database& db );

void database::initialize_indexes()
{
  initialize_core_indexes( *this );
  _my->_plugin_index_signal();
}

void database::initialize_irreversible_storage()
{
  auto s = get_segment_manager();
  last_irreversible_object = s->find_or_construct<irreversible_block_data_type>( "irreversible" )(
    allocator< irreversible_block_data_type >( s )
  );
  _my->_last_irreversible_block_num.store( last_irreversible_object->_irreversible_block_num, std::memory_order_release );

  cached_lib.store( last_irreversible_object->_irreversible_block_data.create_full_block() );
}

void database::on_segment_remapped()
{
  reset_singleton_cache();
  // the hint is an undo change count of proposal_index, and the rebuilt index wrapper counts from zero again
  set_may_have_removed_proposals();
  last_irreversible_object = get_segment_manager()->find<irreversible_block_data_type>( "irreversible" ).first;
  FC_ASSERT( last_irreversible_object != nullptr, "Irreversible block data is missing from the remapped storage" );
  if( _comments_handler )
    _comments_handler->on_segment_remapped();
}

void database::verify_match_of_state_objects_definitions_from_shm()
{
  FC_ASSERT(_my->_decoded_types_data_storage);
  const std::string shm_decoded_state_objects_data = get_decoded_state_objects_data_from_shm();

  if (shm_decoded_state_objects_data.empty())
    set_decoded_state_objects_data(_my->_decoded_types_data_storage->generate_decoded_types_data_json_string());
  else
    util::verify_match_of_state_definitions(*(_my->_decoded_types_data_storage), shm_decoded_state_objects_data);

  _my->delete_decoded_types_data_storage();
}

std::unique_ptr<util::decoded_types_data_storage> database::collect_current_state_definitions()
{
  FC_ASSERT( !_my->_decoded_types_data_storage, "State definitions are being collected already" );

  _my->create_new_decoded_types_data_storage();
  _collecting_state_definitions_only = true;
  BOOST_SCOPE_EXIT( this_ )
  {
    this_->_collecting_state_definitions_only = false;
    this_->_my->_decoded_types_data_storage.reset();
  } BOOST_SCOPE_EXIT_END

  _my->_decoded_types_data_storage->register_new_type<irreversible_block_data_type>();
  initialize_indexes();
  return std::move( _my->_decoded_types_data_storage );
}

void database::verify_match_of_state_objects_definitions( const std::string& decoded_state_objects_data )
{
  util::verify_match_of_state_definitions( *collect_current_state_definitions(), decoded_state_objects_data );
}

void database::verify_match_of_state_objects_serialization( const std::string& serialized_state_objects_data )
{
  util::verify_match_of_state_serialization( *collect_current_state_definitions(), serialized_state_objects_data );
}

std::string database::get_current_state_objects_serialization_data()
{
  return collect_current_state_definitions()->generate_serialized_types_data_json_string();
}

void database::verify_match_of_blockchain_configuration()
{
  const std::string full_stored_blockchain_config_json = get_blockchain_config_from_shm();

  if (full_stored_blockchain_config_json.empty())
  {
    fc::variant full_current_blockchain_config_as_variant;
    fc::to_variant(protocol::get_config(get_treasury_name(), get_chain_id()), full_current_blockchain_config_as_variant);
    set_blockchain_config(fc::json::to_string(full_current_blockchain_config_as_variant));
  }
  else
    verify_match_of_blockchain_configuration(get_treasury_name(), full_stored_blockchain_config_json);
}

void database::verify_match_of_blockchain_configuration( const std::string& stored_blockchain_config_json ) const
{
  // newly created state is at hardfork 0; the treasury name is excluded from the comparison anyway
  verify_match_of_blockchain_configuration( get_treasury_name( 0 ), stored_blockchain_config_json );
}

void database::verify_match_of_blockchain_configuration( const std::string& treasury_name, const std::string& full_stored_blockchain_config_json ) const
{
  fc::mutable_variant_object current_blockchain_config = protocol::get_config(treasury_name, get_chain_id());
  fc::variant full_current_blockchain_config_as_variant;
  fc::to_variant(current_blockchain_config, full_current_blockchain_config_as_variant);

  if (full_stored_blockchain_config_json != fc::json::to_string(full_current_blockchain_config_as_variant))
    util::verify_match_of_blockchain_configuration(current_blockchain_config, full_current_blockchain_config_as_variant, full_stored_blockchain_config_json);
}

std::string database::get_current_decoded_types_data_json()
{
  FC_ASSERT(_my->_decoded_types_data_storage && "No storage - no types");
  const std::string decoded_types_data_json = _my->_decoded_types_data_storage->generate_decoded_types_data_json_string();
  _my->delete_decoded_types_data_storage();
  return decoded_types_data_json;
}

const std::string& database::get_json_schema()const
{
  return _json_schema;
}

void database::init_schema()
{
  /*done_adding_indexes();

  db_schema ds;

  std::vector< std::shared_ptr< abstract_schema > > schema_list;

  std::vector< object_schema > object_schemas;
  get_object_schemas( object_schemas );

  for( const object_schema& oschema : object_schemas )
  {
    ds.object_types.emplace_back();
    ds.object_types.back().space_type.first = oschema.space_id;
    ds.object_types.back().space_type.second = oschema.type_id;
    oschema.schema->get_name( ds.object_types.back().type );
    schema_list.push_back( oschema.schema );
  }

  std::shared_ptr< abstract_schema > operation_schema = get_schema_for_type< operation >();
  operation_schema->get_name( ds.operation_type );
  schema_list.push_back( operation_schema );

  for( const std::pair< std::string, std::shared_ptr< custom_operation_interpreter > >& p : _custom_operation_interpreters )
  {
    ds.custom_operation_types.emplace_back();
    ds.custom_operation_types.back().id = p.first;
    schema_list.push_back( p.second->get_operation_schema() );
    schema_list.back()->get_name( ds.custom_operation_types.back().type );
  }

  graphene::db::add_dependent_schemas( schema_list );
  std::sort( schema_list.begin(), schema_list.end(),
    []( const std::shared_ptr< abstract_schema >& a,
        const std::shared_ptr< abstract_schema >& b )
    {
      return a->id < b->id;
    } );
  auto new_end = std::unique( schema_list.begin(), schema_list.end(),
    []( const std::shared_ptr< abstract_schema >& a,
        const std::shared_ptr< abstract_schema >& b )
    {
      return a->id == b->id;
    } );
  schema_list.erase( new_end, schema_list.end() );

  for( std::shared_ptr< abstract_schema >& s : schema_list )
  {
    std::string tname;
    s->get_name( tname );
    FC_ASSERT( ds.types.find( tname ) == ds.types.end(), "types with different ID's found for name ${tname}", ("tname", tname) );
    std::string ss;
    s->get_str_schema( ss );
    ds.types.emplace( tname, ss );
  }

  _json_schema = fc::json::to_string( ds );
  return;*/
}

void database::init_genesis()
{
  try
  {
    struct auth_inhibitor
    {
      auth_inhibitor(database& db) : db(db), old_flags(db.get_node_skip_flags())
      { db.set_node_skip_flags( old_flags | skip_authority_check ); }
      ~auth_inhibitor()
      { db.set_node_skip_flags( old_flags ); }
    private:
      database& db;
      uint32_t old_flags;
    } inhibitor(*this);

    // Create blockchain accounts
    public_key_type init_public_key( HIVE_INIT_PUBLIC_KEY );
    const authority locked_auth( 1 );

    const auto& miner_account = create< account_object >( HIVE_MINER_ACCOUNT, HIVE_GENESIS_TIME );
    create< account_authority_object >( miner_account, locked_auth, locked_auth, locked_auth );

    const auto& null_account = create< account_object >( HIVE_NULL_ACCOUNT, HIVE_GENESIS_TIME );
    create< account_authority_object >( null_account, locked_auth, locked_auth, locked_auth );

#if defined(IS_TEST_NET) || defined(HIVE_CONVERTER_ICEBERG_PLUGIN_ENABLED)
    const auto& old_treasury = create< account_object >( OBSOLETE_TREASURY_ACCOUNT, HIVE_GENESIS_TIME );
    create< account_authority_object >( old_treasury, locked_auth, locked_auth, locked_auth );
    const auto& new_treasury = create< account_object >( NEW_HIVE_TREASURY_ACCOUNT, HIVE_GENESIS_TIME );
    create< account_authority_object >( new_treasury, locked_auth, locked_auth, locked_auth );
#endif

    const authority open_auth( 0 );
    const auto& temp_account = create< account_object >( HIVE_TEMP_ACCOUNT, HIVE_GENESIS_TIME );
    create< account_authority_object >( temp_account, open_auth, open_auth, open_auth );

    const auto init_witness = [&]( const account_name_type& account_name )
    {
      const auto& witness_account = create< account_object >( account_name, HIVE_GENESIS_TIME, init_public_key );
      const authority init_auth( 1, init_public_key, 1 );
      create< account_authority_object >( witness_account, init_auth, init_auth, init_auth );

      create< witness_object >( [&]( witness_object& w )
      {
        w.owner        = account_name;
        w.signing_key  = init_public_key;
        w.schedule = witness_object::miner;
      } );
    };

    for( int i = 0; i < HIVE_NUM_INIT_MINERS; ++i )
      init_witness( HIVE_INIT_MINER_NAME + ( i ? fc::to_string( i ) : std::string() ) );

#ifdef USE_ALTERNATE_CHAIN_ID
    for( const auto& witness : configuration_data.get_init_witnesses() )
      init_witness( witness );
#endif

    // "steem" account was used as system account even before it was officially created; that bug
    // didn't have effect on the blockchain by chance, but caused problems during optimizations, so
    // now the account is officially created as system account (with all the same features it had -
    // there is not much difference between mined account and genesis one, just creation time);
    // the following transaction mined that account officially:
    // https://hiveblocks.com/tx/46ddcba847f2297d13e32be07d72d15c530a7271
    {
      const char* STEEM_ACCOUNT_NAME = "steem";
      auto STEEM_PUBLIC_KEY = public_key_type( HIVE_STEEM_PUBLIC_KEY_STR );
      const auto& steem_account = create< account_object >( STEEM_ACCOUNT_NAME, STEEM_PUBLIC_KEY, HIVE_GENESIS_TIME, HIVE_GENESIS_TIME, true, nullptr, true, VEST_asset( 0 ) );
      {
#ifdef USE_ALTERNATE_CHAIN_ID
        const authority steem_auth( 1, STEEM_PUBLIC_KEY, 1, init_public_key, 1 );
#else
        const authority steem_auth( 1, STEEM_PUBLIC_KEY, 1 );
#endif
        create< account_authority_object >( steem_account, steem_auth, steem_auth, steem_auth );
      }
    }

    const auto& dgpo = create< dynamic_global_property_object >( HIVE_INIT_MINER_NAME );
    create< hardfork_property_object >( HIVE_GENESIS_TIME );
    temp_HIVE_balance initial_reward_balance;
    const auto& rf = create< reward_fund_object >( HIVE_POST_REWARD_FUND_NAME, std::move( initial_reward_balance ), HIVE_GENESIS_TIME );
    // As a shortcut in payout processing, we use the id as an array index.
    // The IDs must be assigned this way. The assertion is a dummy check to ensure this happens.
    FC_ASSERT( rf.get_id() == reward_fund_id_type() );

#if defined(IS_TEST_NET) || defined(HIVE_CONVERTER_ICEBERG_PLUGIN_ENABLED)
    const auto& feed_history = create< feed_history_object >( [&]( feed_history_object& o )
    {
      o.current_median_history = HBD_price( 1, 1 );
      o.market_median_history = o.current_median_history;
      o.current_min_history = o.current_median_history;
      o.current_max_history = o.current_median_history;
    } );
    // issue initial token supply to balance of first miner
    if( HIVE_INIT_SUPPLY != 0 || HIVE_HBD_INIT_SUPPLY != 0 )
    {
      HIVE_asset to_vest( HIVE_INITIAL_VESTING );

      temp_HIVE_balance init_hive_balance;
      temp_HBD_balance init_hbd_balance;
      temp_VEST_balance init_vest_balance;
      modify( dgpo, [&]( dynamic_global_property_object& gpo )
      {
        init_hive_balance = gpo.issue_HIVE( HIVE_asset( HIVE_INIT_SUPPLY ) );
        init_hbd_balance = gpo.issue_HBD( HBD_asset( HIVE_HBD_INIT_SUPPLY ), feed_history.current_median_history );
        gpo.access_initial_hbd_supply() = HBD_asset( HIVE_HBD_INIT_SUPPLY );
        temp_HIVE_balance to_be_vested;
        to_be_vested.transfer_from( init_hive_balance, to_vest );
        init_vest_balance = gpo.convert_HIVE_to_VESTS( to_be_vested, HIVE_INITIAL_VESTING_PRICE );
      } );
      modify( get_account( HIVE_INIT_MINER_NAME ), [&]( account_object& a )
      {
        a.access_hive_balance().transfer_from( init_hive_balance );
        a.access_hbd_balance().transfer_from( init_hbd_balance );
        a.access_vesting().transfer_from( init_vest_balance );
      } );
      update_virtual_supply();
    }
#else
    // Nothing to do
    create< feed_history_object >( [&]( feed_history_object& o ) {});
    FC_ASSERT( HIVE_INIT_SUPPLY == 0 && HIVE_HBD_INIT_SUPPLY == 0, "Wrong configuration" );
      // for mainnet these values must be 0, mirrornet should be compatible
#endif

    for( int i = 0; i < 0x10000; i++ )
      create< block_summary_object >( [&]( block_summary_object& ) {});

    // Create witness scheduler
    create< witness_schedule_object >( [&]( witness_schedule_object& wso )
    {
      FC_TODO( "Copied from witness_schedule.cpp, do we want to abstract this to a separate function?" );
      wso.current_shuffled_witnesses[0] = HIVE_INIT_MINER_NAME;
      util::rd_system_params account_subsidy_system_params;
      account_subsidy_system_params.resource_unit = HIVE_ACCOUNT_SUBSIDY_PRECISION;
      account_subsidy_system_params.decay_per_time_unit_denom_shift = HIVE_RD_DECAY_DENOM_SHIFT;
      util::rd_user_params account_subsidy_user_params;
      account_subsidy_user_params.budget_per_time_unit = wso.median_props.account_subsidy_budget;
      account_subsidy_user_params.decay_per_time_unit = wso.median_props.account_subsidy_decay;

      util::rd_user_params account_subsidy_per_witness_user_params;
      int64_t w_budget = wso.median_props.account_subsidy_budget;
      w_budget = (w_budget * HIVE_WITNESS_SUBSIDY_BUDGET_PERCENT) / HIVE_100_PERCENT;
      w_budget = std::min( w_budget, int64_t(std::numeric_limits<int32_t>::max()) );
      uint64_t w_decay = wso.median_props.account_subsidy_decay;
      w_decay = (w_decay * HIVE_WITNESS_SUBSIDY_DECAY_PERCENT) / HIVE_100_PERCENT;
      w_decay = std::min( w_decay, uint64_t(std::numeric_limits<uint32_t>::max()) );

      account_subsidy_per_witness_user_params.budget_per_time_unit = int32_t(w_budget);
      account_subsidy_per_witness_user_params.decay_per_time_unit = uint32_t(w_decay);

      util::rd_setup_dynamics_params( account_subsidy_user_params, account_subsidy_system_params, wso.account_subsidy_rd );
      util::rd_setup_dynamics_params( account_subsidy_per_witness_user_params, account_subsidy_system_params, wso.account_subsidy_witness_rd );
    } );

    // Create collector of state stamps - stamps can be published from the start, but blocks can only
    // carry them since HF29, so the first block after HF29 commits everything published before it
    create< state_stamp_data_object >();
  }
  FC_CAPTURE_AND_RETHROW()
}

void database::set_live_flush_interval( uint32_t flush_blocks )
{
  _live_flush_blocks = flush_blocks;
}

void database::set_flush_interval( uint32_t flush_blocks )
{
  _flush_blocks = flush_blocks;
  // 0 means "nothing scheduled" - the next applied block flushes and schedules from itself.
  _next_flush_block = 0;
}

// Helper class for signal handler benchmarking
template <typename TFunction> struct fcall {};

template <typename TResult, typename... TArgs>
struct fcall<TResult(TArgs...)>
{
  using TNotification = std::function<TResult(TArgs...)>;

  fcall() = default;
  fcall(const TNotification& func, util::advanced_benchmark_dumper& dumper,
    const abstract_plugin& plugin, const std::string& context, const std::string& item_name)
    : _func(func), _benchmark_dumper(dumper),
      _benchmark_counter( util::advanced_benchmark_dumper::register_counter( context, item_name ) ) {}

  void operator () (TArgs&&... args)
  {
    util::advanced_benchmark_dumper::measurement benchmark( _benchmark_dumper );

    _func(std::forward<TArgs>(args)...);

    benchmark.stop( _benchmark_counter );
  }

private:
  TNotification                                     _func;
  util::advanced_benchmark_dumper&                  _benchmark_dumper;
  util::advanced_benchmark_dumper::counter_id_type  _benchmark_counter;
};

template <typename TResult, typename... TArgs>
struct fcall<std::function<TResult(TArgs...)>>
  : public fcall<TResult(TArgs...)>
{
  typedef fcall<TResult(TArgs...)> TBase;
  using TBase::TBase;
};

// Local helper function for connecting signal handlers with benchmarking support
template <bool IS_PRE_OPERATION, typename TSignal, typename TNotification>
database::signal_connection_ptr connect_signal_impl( TSignal& signal, const TNotification& func,
  util::advanced_benchmark_dumper& benchmark_dumper,
  const abstract_plugin& plugin, int32_t group, const std::string& item_name )
{
  fcall<TNotification> fcall_wrapper( func, benchmark_dumper, plugin,
    util::advanced_benchmark_dumper::generate_context_desc<IS_PRE_OPERATION>( plugin.get_name() ), item_name );

  return hive::utilities::make_signal_connection_ptr( signal.connect(group, fcall_wrapper) );
}

// Local helper function for connecting operation handlers with benchmarking support (separate counter for each operation)
template <bool IS_PRE_OPERATION, typename TSignal>
database::signal_connection_ptr connect_operation_signal_impl( TSignal& signal, const database::apply_operation_handler_t& func,
  util::advanced_benchmark_dumper& benchmark_dumper, const abstract_plugin& plugin, int32_t group )
{
  // shared by all copies of the handler (counters are registered on first use)
  auto benchmark_counters = std::make_shared< util::advanced_benchmark_dumper::variant_counters< operation > >(
    util::advanced_benchmark_dumper::generate_context_desc< IS_PRE_OPERATION >( plugin.get_name() ) );
  auto complex_func = [&benchmark_dumper, func, benchmark_counters]( const operation_notification& o )
  {
    util::advanced_benchmark_dumper::measurement benchmark( benchmark_dumper );

    func( o );

    benchmark.stop( *benchmark_counters, o.op );
  };

  return hive::utilities::make_signal_connection_ptr( signal.connect( group, complex_func ) );
}

database::signal_connection_ptr database::add_pre_apply_operation_handler( const apply_operation_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_operation_signal_impl<true>( _my->_pre_apply_operation_signal, func, _benchmark_dumper, plugin, group );
}

database::signal_connection_ptr database::add_post_apply_operation_handler( const apply_operation_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_operation_signal_impl<false>( _my->_post_apply_operation_signal, func, _benchmark_dumper, plugin, group );
}

database::signal_connection_ptr database::add_pre_apply_transaction_handler( const apply_transaction_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<true>(_my->_pre_apply_transaction_signal, func, _benchmark_dumper, plugin, group, "transaction");
}

database::signal_connection_ptr database::add_post_apply_transaction_handler( const apply_transaction_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_post_apply_transaction_signal, func, _benchmark_dumper, plugin, group, "transaction");
}

database::signal_connection_ptr database::add_pre_apply_custom_operation_handler ( const apply_custom_operation_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl< true >(_my->_pre_apply_custom_operation_signal, func, _benchmark_dumper, plugin, group, "custom");
}

database::signal_connection_ptr database::add_post_apply_custom_operation_handler( const apply_custom_operation_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl< false >(_my->_post_apply_custom_operation_signal, func, _benchmark_dumper, plugin, group, "custom");
}

database::signal_connection_ptr database::add_pre_apply_block_handler( const apply_block_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<true>(_my->_pre_apply_block_signal, func, _benchmark_dumper, plugin, group, "block");
}

database::signal_connection_ptr database::add_post_apply_block_handler( const apply_block_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_post_apply_block_signal, func, _benchmark_dumper, plugin, group, "block");
}

database::signal_connection_ptr database::add_fail_apply_block_handler( const apply_block_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_fail_apply_block_signal, func, _benchmark_dumper, plugin, group, "failed block");
}

database::signal_connection_ptr database::add_irreversible_block_handler( const irreversible_block_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_on_irreversible_block, func, _benchmark_dumper, plugin, group, "irreversible");
}

database::signal_connection_ptr database::add_switch_fork_handler( const switch_fork_handler_t& func,
                                                                      const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_switch_fork_signal, func, _benchmark_dumper, plugin, group, "switch_fork");
}

database::signal_connection_ptr database::add_pre_reindex_handler(const reindex_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<true>(_my->_pre_reindex_signal, func, _benchmark_dumper, plugin, group, "reindex");
}

database::signal_connection_ptr database::add_post_reindex_handler(const reindex_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_post_reindex_signal, func, _benchmark_dumper, plugin, group, "reindex");
}

database::signal_connection_ptr database::add_finish_push_block_handler( const push_block_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_finish_push_block_signal, func, _benchmark_dumper, plugin, group, "block");
}

database::signal_connection_ptr database::add_prepare_snapshot_handler(const prepare_snapshot_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<true>(_my->_prepare_snapshot_signal, func, _benchmark_dumper, plugin, group, "prepare_snapshot");
}

database::signal_connection_ptr database::add_snapshot_supplement_handler(const prepare_snapshot_data_supplement_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<true>(_my->_prepare_snapshot_supplement_signal, func, _benchmark_dumper, plugin, group, "prepare_snapshot_data_supplement");
}

database::signal_connection_ptr database::add_snapshot_supplement_handler(const load_snapshot_data_supplement_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<true>(_my->_load_snapshot_supplement_signal, func, _benchmark_dumper, plugin, group, "load_snapshot_data_supplement");
}

database::signal_connection_ptr database::add_comment_reward_handler(const comment_reward_notification_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<true>(_my->_comment_reward_signal, func, _benchmark_dumper, plugin, group, "comment_reward");
}

database::signal_connection_ptr database::add_end_of_syncing_handler(const end_of_syncing_notification_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<false>(_my->_end_of_syncing_signal, func, _benchmark_dumper, plugin, group, "->syncing_end");
}

database::signal_connection_ptr database::add_wipe_handler(const wipe_notification_handler_t& func, const abstract_plugin& plugin, int32_t group)
{
  return connect_signal_impl<false>(_my->_wipe_signal, func, _benchmark_dumper, plugin, group, "wipe storages");
}

database::signal_connection_ptr database::add_flush_handler( const flush_handler_t& func,
  const abstract_plugin& plugin, int32_t group )
{
  return connect_signal_impl<false>(_my->_flush_signal, func, _benchmark_dumper, plugin, group, "flush");
}

database::signal_connection_ptr database::add_plugin_index_handler( const std::function<void()>& func )
{
  return hive::utilities::make_signal_connection_ptr( _my->_plugin_index_signal.connect( func ) );
}

} } // hive::chain
