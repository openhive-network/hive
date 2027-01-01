#ifdef IS_TEST_NET

#include <boost/test/unit_test.hpp>

#include <hive/chain/full_transaction.hpp>
#include <hive/utilities/tempdir.hpp>

#include "../db_fixture/hived_fixture.hpp"

#include <functional>
#include <optional>
#include <string>

using namespace hive::chain;
using namespace hive::protocol;

namespace {

const std::string validate_operations_option = "validate-operations-during-replay";
const std::string validate_all_option = "validate-during-replay";

const std::string invalid_memo( HIVE_MAX_MEMO_SIZE, 'x' );

// the state a replay can differ in: what the transfers of the block log moved and where the chain ended
struct replayed_state
{
  uint32_t head_block_num;
  block_id_type head_block_id;
  HIVE_asset initminer_balance;
  HIVE_asset temp_balance;
  HIVE_asset current_supply;
};

hived_fixture::config_arg_override_t base_config( const fc::path& data_dir )
{
  return { hived_fixture::config_line_t( { "shared-file-dir", { data_dir.string() } } ) };
}

signed_transaction transfer_to_temp( const database& db, const std::string& memo, uint32_t expiration_offset )
{
  transfer_operation op;
  op.from = HIVE_INIT_MINER_NAME;
  op.to = HIVE_TEMP_ACCOUNT;
  op.amount = ASSET( "1.000 TESTS" );
  op.memo = memo;
  signed_transaction trx;
  trx.operations.push_back( op );
  trx.set_expiration( db.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION - expiration_offset );
  trx.set_reference_block( db.head_block_id() );
  return trx;
}

// enough blocks after the tested ones for all of them to become irreversible and reach the block log
const uint32_t trailing_blocks = 30;

// writes a block log holding a valid transfer, then whatever add_block_content puts in the next block,
// and returns the number of its head block
uint32_t build_block_log( const fc::path& data_dir, const std::function< void( hived_fixture& ) >& add_block_content )
{
  hived_fixture fixture( true /*remove_db_files*/, true /*disable_p2p*/, data_dir.string() );
  fixture.postponed_init( base_config( data_dir ) );
  fixture.generate_block();
  fixture.push_transaction( transfer_to_temp( *fixture.db, "valid", 1 ), fixture.init_account_priv_key );
  fixture.generate_block();
  add_block_content( fixture );
  fixture.generate_blocks( trailing_blocks );
  return fixture.db->head_block_num();
}

void add_nothing( hived_fixture& )
{
}

void add_transfer_with_wrong_signature( hived_fixture& fixture )
{
  const uint32_t skip = database::skip_transaction_signatures | database::skip_authority_check;
  fixture.push_transaction_ex( transfer_to_temp( *fixture.db, "wrong signature", 2 ),
    fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "not the key of initminer" ) ) ), skip );
  fixture.generate_block( skip );
}

void add_transfer_failing_validate( hived_fixture& fixture )
{
  const uint32_t skip = database::skip_validate;
  fixture.push_transaction_ex( transfer_to_temp( *fixture.db, invalid_memo, 2 ), fixture.init_account_priv_key, skip );
  fixture.generate_block( skip );
}

// replays the block log in data_dir with the given replay options and returns the state it reached
replayed_state replay( const fc::path& data_dir, const std::vector< std::string >& options )
{
  hived_fixture fixture( false /*remove_db_files*/, true /*disable_p2p*/, data_dir.string() );
  auto config = base_config( data_dir );
  config.emplace_back( hived_fixture::config_line_t( { "force-replay", { "" } } ) );
  for( const std::string& option : options )
    config.emplace_back( hived_fixture::config_line_t( { option, { "" } } ) );
  fixture.postponed_init( config );
  const database& db = *fixture.db;
  return { db.head_block_num(), db.head_block_id(), db.get_account( HIVE_INIT_MINER_NAME ).get_hive_balance(),
           db.get_account( HIVE_TEMP_ACCOUNT ).get_hive_balance(), db.get_dynamic_global_properties().get_current_supply() };
}

// replays and returns the detail of the exception that stopped the replay, if any
std::optional< std::string > replay_error( const fc::path& data_dir, const std::vector< std::string >& options )
{
  try
  {
    replay( data_dir, options );
  }
  catch( const fc::exception& e )
  {
    return e.to_detail_string();
  }
  return std::nullopt;
}

void check_same_state( const replayed_state& actual, const replayed_state& expected )
{
  BOOST_CHECK_EQUAL( actual.head_block_num, expected.head_block_num );
  BOOST_CHECK_EQUAL( actual.head_block_id.str(), expected.head_block_id.str() );
  BOOST_CHECK_EQUAL( actual.initminer_balance.amount.value, expected.initminer_balance.amount.value );
  BOOST_CHECK_EQUAL( actual.temp_balance.amount.value, expected.temp_balance.amount.value );
  BOOST_CHECK_EQUAL( actual.current_supply.amount.value, expected.current_supply.amount.value );
}

uint64_t signatures_recovered()
{
  return full_transaction_type::get_number_of_signatures_recovered();
}

} // namespace

BOOST_AUTO_TEST_SUITE( replay_validation_tests )

BOOST_AUTO_TEST_CASE( every_replay_mode_reaches_the_same_state )
{
  try
  {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    const uint32_t head_block_num = build_block_log( data_dir.path(), add_nothing );

    const replayed_state ordinary = replay( data_dir.path(), {} );
    BOOST_REQUIRE_EQUAL( ordinary.head_block_num, head_block_num );
    BOOST_REQUIRE_GT( ordinary.temp_balance.amount.value, 0 );

    uint64_t recovered_before = signatures_recovered();
    check_same_state( replay( data_dir.path(), { validate_operations_option } ), ordinary );
    BOOST_CHECK_EQUAL( signatures_recovered(), recovered_before );

    recovered_before = signatures_recovered();
    check_same_state( replay( data_dir.path(), { validate_all_option } ), ordinary );
    BOOST_CHECK_GT( signatures_recovered(), recovered_before );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( operation_validation_replay_ignores_signatures )
{
  try
  {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    const uint32_t head_block_num = build_block_log( data_dir.path(), add_transfer_with_wrong_signature );

    const replayed_state ordinary = replay( data_dir.path(), {} );
    BOOST_REQUIRE_EQUAL( ordinary.head_block_num, head_block_num );

    const uint64_t recovered_before = signatures_recovered();
    check_same_state( replay( data_dir.path(), { validate_operations_option } ), ordinary );
    BOOST_CHECK_EQUAL( signatures_recovered(), recovered_before );

    const std::optional< std::string > full_validation_error = replay_error( data_dir.path(), { validate_all_option } );
    BOOST_REQUIRE( full_validation_error );
    BOOST_CHECK_NE( full_validation_error->find( "Missing Active Authority" ), std::string::npos );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( operation_validation_replay_stops_on_invalid_operation )
{
  try
  {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    const uint32_t head_block_num = build_block_log( data_dir.path(), add_transfer_failing_validate );

    BOOST_REQUIRE_EQUAL( replay( data_dir.path(), {} ).head_block_num, head_block_num );

    const std::optional< std::string > error = replay_error( data_dir.path(), { validate_operations_option } );
    BOOST_REQUIRE( error );
    BOOST_CHECK_NE( error->find( "Transfer memo is too large" ), std::string::npos );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( both_validating_replay_options_are_refused )
{
  try
  {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    build_block_log( data_dir.path(), add_nothing );

    const std::optional< std::string > error =
      replay_error( data_dir.path(), { validate_operations_option, validate_all_option } );
    BOOST_REQUIRE( error );
    BOOST_CHECK_NE( error->find( "--" + validate_operations_option ), std::string::npos );
    BOOST_CHECK_NE( error->find( "--" + validate_all_option ), std::string::npos );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_SUITE_END()

#endif
