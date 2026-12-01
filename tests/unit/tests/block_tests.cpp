/*
  * Copyright (c) 2020-2026 Hive blockchain community contributors.
  * Hive is a decentralized, open-source blockchain project maintained by its community.
  *
  * Copyright (c) 2015 Cryptonomex, Inc., and contributors.
  *
  * The MIT License
  *
  * Permission is hereby granted, free of charge, to any person obtaining a copy
  * of this software and associated documentation files (the "Software"), to deal
  * in the Software without restriction, including without limitation the rights
  * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  * copies of the Software, and to permit persons to whom the Software is
  * furnished to do so, subject to the following conditions:
  *
  * The above copyright notice and this permission notice shall be included in
  * all copies or substantial portions of the Software.
  *
  * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  * THE SOFTWARE.
  */
#ifdef IS_TEST_NET
#include <boost/test/unit_test.hpp>
#include <boost/range/iterator_range.hpp>

#include <hive/chain/block_storage_interface.hpp>
#include <hive/chain/hive_fwd.hpp>
#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/sync_block_writer.hpp>
#include <hive/chain/index.hpp>
#include <hive/chain/notifications.hpp>
#include <hive/chain/irreversible_block_data.hpp>
#include <hive/chain/shared_db_merkle.hpp>

#include <hive/protocol/exceptions.hpp>

#include <hive/chain/database.hpp>
#include <hive/chain/detail/state/convert_request_object.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object.hpp>
#include <hive/chain/detail/state/escrow_object.hpp>
#include <hive/chain/detail/state/savings_withdraw_object.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object.hpp>
#include <hive/chain/detail/state/feed_history_object.hpp>
#include <hive/chain/detail/state/limit_order_object.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object.hpp>
#include <hive/chain/detail/state/reward_fund_object.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object.hpp>

#include <hive/chain/external_storage/memory_comment_archive.hpp>
#include <hive/chain/external_storage/placeholder_comment_archive.hpp>
#include <hive/chain/detail/state/comment_object.hpp>
#include <hive/chain/detail/state/witness_objects.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object.hpp>
#include <hive/chain/detail/state/global_property_object.hpp>
// Multiindex headers for index type definitions
#include <hive/chain/detail/state/comment_object_multiindex.hpp>
#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/detail/state/dhf_objects_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>
#include <hive/chain/detail/state/limit_order_object_multiindex.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object_multiindex.hpp>
#include <hive/chain/detail/state/convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/escrow_object_multiindex.hpp>
#include <hive/chain/detail/state/savings_withdraw_object_multiindex.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object_multiindex.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object_multiindex.hpp>
#include <hive/chain/rc/rc_objects_multiindex.hpp>

#include <hive/plugins/account_history_rocksdb/account_history_rocksdb_plugin.hpp>
#include <hive/plugins/account_history_rocksdb/account_history_rocksdb_objects_multiindex.hpp>
#include <hive/plugins/witness/block_producer.hpp>

#include <hive/utilities/signal.hpp>
#include <hive/utilities/tempdir.hpp>
#include <hive/utilities/database_configuration.hpp>

#include <fc/bitutil.hpp>
#include <fc/crypto/digest.hpp>
#include <fc/log/appender.hpp>
#include <fc/log/log_message.hpp>
#include <fc/scoped_exit.hpp>

#include <atomic>
#include <limits>
#include <thread>

#include "../db_fixture/clean_database_fixture.hpp"
#include "../undo_data/index_consistency.hpp"

using namespace hive;
using namespace hive::chain;
using namespace hive::protocol;
using namespace hive::plugins;

#define TEST_SHARED_MEM_SIZE (1024 * 1024 * database_fixture::shared_file_size_small)

namespace fc
{
  std::ostream& boost_test_print_type(std::ostream& ostr, const ripemd160& hash)
  {
    ostr << hash.str();
    return ostr;
  }
}

namespace std {
//see https://stackoverflow.com/questions/17572583/boost-check-fails-to-compile-operator-for-custom-types/17573165#17573165

std::ostream& operator<<( std::ostream& o, const block_flow_control::phase& p )
{
  switch( p )
  {
  case block_flow_control::phase::REQUEST: return o << "REQUEST";
  case block_flow_control::phase::START: return o << "START";
  case block_flow_control::phase::FORK_DB: return o << "FORK_DB";
  case block_flow_control::phase::FORK_APPLY: return o << "FORK_APPLY";
  case block_flow_control::phase::FORK_IGNORE: return o << "FORK_IGNORE";
  case block_flow_control::phase::FORK_NORMAL: return o << "FORK_NORMAL";
  case block_flow_control::phase::TXS_EXECUTED: return o << "TXS_EXECUTED";
  case block_flow_control::phase::APPLIED: return o << "APPLIED";
  case block_flow_control::phase::END: return o << "END";
  }
  return o << "<broken 'phase' enum value>";
}

}

BOOST_AUTO_TEST_SUITE(block_tests)

void open_test_database( database& db, block_storage_i& block_storage,
  const fc::path& dir, appbase::application& app, bool log_hardforks = false )
{
  auto comment_archive = std::make_shared<placeholder_comment_archive>( db );
  db.set_comments_handler( comment_archive );
  hive::chain::open_args args;
  hive::chain::block_storage_i::block_log_open_args bl_args;
  args.data_dir = dir;
  args.shared_mem_dir = dir;
  args.shared_file_size = TEST_SHARED_MEM_SIZE;
  args.database_cfg = hive::utilities::default_database_configuration();
  configuration_data.set_initial_asset_supply( HIVE_INITIAL_TEST_SUPPLY, HBD_INITIAL_TEST_SUPPLY, HP_INITIAL_TEST_SUPPLY );
  db._log_hardforks = log_hardforks;
  bl_args.data_dir = dir;
  db.pre_open( args );
  db.with_write_lock([&]()
  {
    block_storage.open_and_init( bl_args, true/*read_only*/, true/*allow_artifacts_regeneration*/, &db );
  });
  db.open( args );
}

#define SET_UP_FIXTURE( REMOVE_DB_FILES, DATA_DIR_PATH_STR ) \
  hived_fixture fixture( REMOVE_DB_FILES ); \
  fixture.postponed_init( \
    { \
      hived_fixture::config_line_t( { "shared-file-dir", \
        { DATA_DIR_PATH_STR } } \
      ) \
    } \
  ); \
  database& db = *(fixture.db); \
  hive::plugins::chain::chain_plugin& chain_plugin = fixture.get_chain_plugin();

BOOST_AUTO_TEST_CASE( generate_empty_blocks )
{
  try {
    fc::time_point_sec now( HIVE_TESTING_GENESIS_TIMESTAMP );
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    std::shared_ptr<full_block_type> b;

    // TODO:  Don't generate this here
    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    std::shared_ptr<full_block_type> cutoff_block;
    {
      SET_UP_FIXTURE( true /*REMOVE_DB_FILES*/, data_dir.path().string() );
      const block_read_i& block_reader = chain_plugin.block_reader();
      witness::block_producer bp( chain_plugin );
      b = GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );

      // TODO:  Change this test when we correct #406
      for( uint32_t i = 1; ; ++i )
      {
        BOOST_CHECK( db.head_block_id() == b->get_block_id() );
        string cur_witness = db.get_scheduled_witness(1);
        b = GENERATE_BLOCK( bp, db.get_slot_time(1), cur_witness,
          init_account_priv_key, database::skip_nothing );
        BOOST_CHECK_EQUAL( b->get_block_header().witness, cur_witness );
        uint32_t cutoff_height = db.get_last_irreversible_block_num();
        if( cutoff_height >= 200 )
        {
          auto block = block_reader.get_block_by_number( cutoff_height );
          BOOST_REQUIRE( block );
          cutoff_block = block;
          break;
        }
      }
    }
    {
      SET_UP_FIXTURE( false /*REMOVE_DB_FILES*/, data_dir.path().string() );
      witness::block_producer bp( chain_plugin );

      BOOST_CHECK_EQUAL( db.head_block_num(), cutoff_block->get_block_num() );

      b = cutoff_block;
      for( uint32_t i = 0; i < 200; ++i )
      {
        BOOST_CHECK( db.head_block_id() == b->get_block_id() );

        string cur_witness = db.get_scheduled_witness(1);
        b = GENERATE_BLOCK( bp, db.get_slot_time(1), cur_witness,
          init_account_priv_key, database::skip_nothing );
      }
      BOOST_CHECK_EQUAL( db.head_block_num(), cutoff_block->get_block_num()+200 );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( undo_block )
{
  try {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    {
      SET_UP_FIXTURE( true /*REMOVE_DB_FILES*/, data_dir.path().string() );
      witness::block_producer bp( chain_plugin );
      fc::time_point_sec now( HIVE_TESTING_GENESIS_TIMESTAMP );
      std::vector< time_point_sec > time_stack;

      auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
      for( uint32_t i = 0; i < 5; ++i )
      {
        now = db.get_slot_time(1);
        time_stack.push_back( now );
        GENERATE_BLOCK( bp, now, db.get_scheduled_witness(1),
          init_account_priv_key, database::skip_nothing );
      }
      BOOST_CHECK_EQUAL( db.head_block_num(), 5 );
      BOOST_CHECK_EQUAL( db.head_block_time(), now );
      db.pop_block();
      time_stack.pop_back();
      now = time_stack.back();
      BOOST_CHECK_EQUAL( db.head_block_num(), 4 );
      BOOST_CHECK_EQUAL( db.head_block_time(), now );
      db.pop_block();
      time_stack.pop_back();
      now = time_stack.back();
      BOOST_CHECK_EQUAL( db.head_block_num(), 3 );
      BOOST_CHECK_EQUAL( db.head_block_time(), now );
      db.pop_block();
      time_stack.pop_back();
      now = time_stack.back();
      BOOST_CHECK_EQUAL( db.head_block_num(), 2 );
      BOOST_CHECK_EQUAL( db.head_block_time(), now );
      for( uint32_t i = 0; i < 5; ++i )
      {
        now = db.get_slot_time(1);
        time_stack.push_back( now );
        auto b = GENERATE_BLOCK( bp, now, db.get_scheduled_witness(1),
          init_account_priv_key, database::skip_nothing );
      }
      BOOST_CHECK_EQUAL( db.head_block_num(), 7 );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

#define SET_UP_FIXTURE_SUFFIX( DATA_DIR_PATH_STR, SUFFIX, COMMON_LOGGING_CONFIG ) \
  hived_fixture fixture ## SUFFIX( true /*remove_db_files*/, true/*disable_p2p*/, DATA_DIR_PATH_STR ); \
  fixture ## SUFFIX.set_logging_config( COMMON_LOGGING_CONFIG ); \
  fixture ## SUFFIX.postponed_init( \
    { \
      hived_fixture::config_line_t( { "shared-file-dir", \
        { DATA_DIR_PATH_STR } } \
      ) \
    } \
  ); \
  database& db ## SUFFIX = *(fixture ## SUFFIX.db); \
  hive::plugins::chain::chain_plugin& chain_plugin ## SUFFIX = fixture ## SUFFIX.get_chain_plugin();

BOOST_AUTO_TEST_CASE( fork_blocks )
{
  try {
    fc::temp_directory data_dir1( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    fc::temp_directory data_dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir2.path().string(), 2, common_logging_config );

    //TODO This test needs 6-7 ish witnesses prior to fork

    witness::block_producer bp1( chain_plugin1 );
    witness::block_producer bp2( chain_plugin2 );

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    for( uint32_t i = 0; i < 10; ++i )
    {
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
                               init_account_priv_key, database::skip_nothing );
      try {
        PUSH_BLOCK( chain_plugin2, b );
      } FC_CAPTURE_AND_RETHROW( ("db2") );
    }
    for( uint32_t i = 10; i < 13; ++i )
    {
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
                               init_account_priv_key, database::skip_nothing );
    }
    string db1_tip = db1.head_block_id().str();
    uint32_t next_slot = 3;
    for( uint32_t i = 13; i < 16; ++i )
    {
      auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(next_slot), db2.get_scheduled_witness(next_slot),
        init_account_priv_key, database::skip_nothing );
      next_slot = 1;
      // notify both databases of the new block.
      // only db2 should switch to the new fork, db1 should not
      PUSH_BLOCK( chain_plugin1, b );
      BOOST_CHECK_EQUAL(db1.head_block_id().str(), db1_tip);
      BOOST_CHECK_EQUAL(db2.head_block_id().str(), b->get_block_id().str());
    }

    string db2_block_13_id = db2.head_block_id().str();
    //The two databases are on distinct forks now, but at the same height. Make a block on db2, make it invalid, then
    //pass it to db1 and assert that db1 successfully switches to the new fork, but only as far as block 13, the last
    //valid block
    std::shared_ptr<full_block_type> good_block;
    BOOST_CHECK_EQUAL(db1.head_block_num(), 13u);
    BOOST_CHECK_EQUAL(db2.head_block_num(), 13u);
    {
      auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
                               init_account_priv_key, database::skip_nothing );
      good_block = b;
      auto bad_block_header = b->get_block_header();
      auto bad_block_txs = b->get_full_transactions();
      signed_transaction tx;
      tx.operations.emplace_back( transfer_operation() );
      bad_block_txs.emplace_back( full_transaction_type::create_from_signed_transaction( tx, pack_type::legacy, false ) );
      BOOST_CHECK_EQUAL(bad_block_header.block_num(), 14u);
      HIVE_CHECK_THROW(PUSH_BLOCK( chain_plugin1, bad_block_header, bad_block_txs, init_account_priv_key ), fc::exception);
    }
    BOOST_CHECK_EQUAL(db1.head_block_num(), 13u);
    BOOST_CHECK_EQUAL(db1.head_block_id().str(), db2_block_13_id);

    // assert that db1 accepts the good version of block 14
    BOOST_CHECK_EQUAL(db2.head_block_num(), 14u);
    PUSH_BLOCK( chain_plugin1, good_block );
    BOOST_CHECK_EQUAL(db1.head_block_id().str(), db2.head_block_id().str());
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

namespace
{
  /// An empty block on top of @p previous, produced by @p witness
  std::shared_ptr<full_block_type> empty_block_on( const block_id_type& previous, const std::string& witness )
  {
    signed_block block;
    block.previous = previous;
    block.witness = witness;
    return full_block_type::create_from_signed_block( block );
  }

  /// The witness the schedule @p db had at block @p schedule_block_num (the head by default) has for the slot of
  /// @p timestamp, as database::get_scheduled_witness() has it, at or before the head's time as well
  account_name_type witness_scheduled_at( const database& db, fc::time_point_sec timestamp,
                                          std::optional< uint32_t > schedule_block_num = {} )
  {
    const witness_schedule_object* wso = db.get_index< witness_schedule_index >().find_at_revision(
      db.get_witness_schedule_object().get_id(), schedule_block_num.value_or( db.head_block_num() ) );
    BOOST_REQUIRE( wso != nullptr );
    const int64_t slot = int64_t( db.get_dynamic_global_properties().get_current_aslot() ) +
                         int64_t( timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL ) -
                         int64_t( db.head_block_time().sec_since_epoch() / HIVE_BLOCK_INTERVAL );
    return wso->current_shuffled_witnesses[ slot % wso->num_scheduled_witnesses ];
  }

  /// A block on @p previous at @p timestamp by @p witness, signed with @p key, carrying @p transactions
  std::shared_ptr<full_block_type> block_by( const block_id_type& previous, const account_name_type& witness,
    fc::time_point_sec timestamp, const fc::ecc::private_key& key, const std::vector< full_transaction_ptr >& transactions = {} )
  {
    block_header header;
    header.previous = previous;
    header.witness = witness;
    header.timestamp = timestamp;
    return full_block_type::create_from_block_header_and_transactions( header, transactions, &key );
  }

  /// A block on @p previous at @p timestamp by the witness the head's schedule has for its slot, signed with @p key
  std::shared_ptr<full_block_type> scheduled_block_on( const database& db, const block_id_type& previous,
    fc::time_point_sec timestamp, const fc::ecc::private_key& key, const std::vector< full_transaction_ptr >& transactions = {} )
  {
    return block_by( previous, witness_scheduled_at( db, timestamp ), timestamp, key, transactions );
  }

  /// A transaction signed with @p key whose transfer from an account that doesn't exist fails when it is applied
  full_transaction_ptr failing_transaction( const database& db, fc::time_point_sec timestamp, const fc::ecc::private_key& key )
  {
    transfer_operation transfer;
    transfer.from = "nobody";
    transfer.to = HIVE_INIT_MINER_NAME;
    transfer.amount = ASSET( "0.001 TESTS" );
    signed_transaction trx;
    trx.operations.push_back( transfer );
    trx.set_expiration( timestamp + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
    const auto pack = serialization_mode_controller::get_current_pack();
    full_transaction_ptr full_transaction = full_transaction_type::create_from_signed_transaction( trx, pack, false );
    full_transaction->sign_transaction( std::vector< fc::ecc::private_key >{ key }, db.get_chain_id(), pack );
    return full_transaction;
  }

  /// As scheduled_block_on(), a block that fails when it is applied (see failing_transaction())
  std::shared_ptr<full_block_type> failing_block_on( const database& db, const block_id_type& previous,
    fc::time_point_sec timestamp, const fc::ecc::private_key& key )
  {
    return scheduled_block_on( db, previous, timestamp, key, { failing_transaction( db, timestamp, key ) } );
  }
}

/// A block whose producer name is longer than any account name is refused before the fork database stores it,
/// whether it links or not, so the walk over the stored blocks never meets such a name.
BOOST_AUTO_TEST_CASE( fork_database_refuses_overlong_producer_name )
{
  try {
    fork_database fork_db;
    const auto first = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    fork_db.start_block( first );
    const std::string longest_name( HIVE_MAX_ACCOUNT_NAME_LENGTH, 'a' );
    const std::string overlong_name( HIVE_MAX_ACCOUNT_NAME_LENGTH + 1, 'a' );

    const auto linked = empty_block_on( first->get_block_id(), overlong_name );
    BOOST_CHECK_THROW( fork_db.push_block( linked ), block_validate_exception );
    BOOST_CHECK( !fork_db.is_known_block( linked->get_block_id() ) );

    // its parent is not stored, so this one would be kept among the blocks that don't link yet
    const auto unlinked = empty_block_on( linked->get_block_id(), overlong_name );
    BOOST_CHECK_THROW( fork_db.push_block( unlinked ), block_validate_exception );
    BOOST_CHECK( !fork_db.is_known_block( unlinked->get_block_id() ) );

    const auto sibling = empty_block_on( first->get_block_id(), longest_name );
    fork_db.push_block( sibling );
    BOOST_CHECK( fork_db.is_known_block( sibling->get_block_id() ) );

    const auto last_block_by_witness = fork_db.get_last_block_generated_by_each_witness();
    BOOST_CHECK_EQUAL( last_block_by_witness.size(), 2u );
    BOOST_CHECK( last_block_by_witness.at( account_name_type( longest_name ) ) == sibling->get_block_id() );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// Heads come ordered by block number, then block id, whatever order the blocks arrived in.
BOOST_AUTO_TEST_CASE( fork_database_heads_ordered_by_number_then_id )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    const auto a2 = empty_block_on( root->get_block_id(), "producera" );
    const auto a3 = empty_block_on( a2->get_block_id(), "producera" );
    const auto b2 = empty_block_on( root->get_block_id(), "producerb" );
    const auto b3 = empty_block_on( b2->get_block_id(), "producerb" );
    const auto c2 = empty_block_on( root->get_block_id(), "producerc" );
    const auto& lower_3 = a3->get_block_id() < b3->get_block_id() ? a3 : b3;
    const auto& higher_3 = a3->get_block_id() < b3->get_block_id() ? b3 : a3;
    const std::vector< block_id_type > expected_heads = {
      c2->get_block_id(), lower_3->get_block_id(), higher_3->get_block_id() };

    for( const auto& arrival_order : { std::vector{ a2, a3, b2, b3, c2 }, std::vector{ b2, b3, a2, a3, c2 } } )
    {
      fork_database fork_db;
      fork_db.start_block( root );
      for( const auto& block : arrival_order )
        fork_db.push_block( block );

      std::vector< block_id_type > heads;
      for( const item_ptr& head : fork_db.fetch_heads() )
        heads.push_back( head->get_block_id() );
      BOOST_CHECK( heads == expected_heads );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// A block whose parent was removed alone has a parent link that expired, which ends its branch: no walk over the
/// stored blocks follows it further. Nothing is found on the main branch below it, no range of blocks or synopsis is
/// made of it, no pair of branches leads from it to another block, and the head isn't popped onto the missing block.
BOOST_AUTO_TEST_CASE( fork_database_walks_end_at_removed_parent )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    const auto a2 = empty_block_on( root->get_block_id(), "producera" );
    const auto a3 = empty_block_on( a2->get_block_id(), "producera" );
    const auto a4 = empty_block_on( a3->get_block_id(), "producera" );
    const auto b2 = empty_block_on( root->get_block_id(), "producerb" );
    fork_database fork_db;
    fork_db.start_block( root );
    for( const auto& block : { a2, a3, a4, b2 } )
      fork_db.push_block( block );
    BOOST_REQUIRE( fork_db.head()->get_block_id() == a4->get_block_id() );
    fork_db.remove( a3->get_block_id() );
    BOOST_REQUIRE( fork_db.fetch_block( a4->get_block_id() )->prev.expired() );

    BOOST_CHECK( !fork_db.walk_main_branch_to_num( 2 ) );
    // two blocks at that height, so the main branch is walked to find it
    BOOST_CHECK( !fork_db.fetch_block_on_main_branch_by_number( 2 ) );
    BOOST_CHECK( fork_db.fetch_block_range_on_main_branch_by_number( 1, 4 ).empty() );
    fc::optional< uint32_t > needed_from_block_log;
    BOOST_CHECK_THROW( fork_db.get_blockchain_synopsis( block_id_type(), 0, needed_from_block_log ), fc::exception );
    BOOST_CHECK( !fork_db.fetch_branch_from( a4->get_block_id(), b2->get_block_id() ) );
    BOOST_CHECK_THROW( fork_db.pop_block(), fc::exception );
    BOOST_CHECK( fork_db.head()->get_block_id() == a4->get_block_id() );
    BOOST_CHECK( fork_db.fetch_block_on_main_branch_by_number( 4 )->get_block_id() == a4->get_block_id() );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// With the unchecked blocks at their bound in all (MAX_UNCHECKED_BLOCKS), a new unchecked block is stored in the place
/// of the oldest unchecked block no checked block builds on, which goes with the unchecked block built on it; then its
/// child, in the room that left, and the new block stays as the parent of its child. With the unchecked blocks of a
/// height at their bound (MAX_UNCHECKED_BLOCKS_PER_HEIGHT), a new one there takes the place of the oldest of them.
BOOST_AUTO_TEST_CASE( fork_database_makes_room_for_unchecked_blocks )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    fork_database fork_db;
    fork_db.start_block( root );
    while( main_branch.size() < 41 )
    {
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
      fork_db.push_block( main_branch.back() );
    }
    const auto at = [&]( uint32_t block_num ) { return main_branch[ block_num - 1 ]->get_block_id(); };
    const auto known = [&]( const std::shared_ptr<full_block_type>& block ) { return fork_db.is_known_block( block->get_block_id() ); };
    const auto push_unchecked = [&]( const std::shared_ptr<full_block_type>& block )
    {
      BOOST_REQUIRE( fork_db.push_block( block, true ) );
      BOOST_REQUIRE( fork_db.is_unchecked_block( block->get_block_id() ) );
    };

    // the oldest two unchecked blocks, the second built on the first
    const auto built_on = empty_block_on( at( 2 ), "builton" );
    const auto oldest_leaf = empty_block_on( built_on->get_block_id(), "oldestleaf" );
    push_unchecked( built_on );
    push_unchecked( oldest_leaf );
    // the others at heights 10 and up, at their bound there
    std::vector< std::shared_ptr<full_block_type> > filler;
    for( uint32_t block_num = 10; filler.size() < fork_database::MAX_UNCHECKED_BLOCKS - 2; ++block_num )
      for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT && filler.size() < fork_database::MAX_UNCHECKED_BLOCKS - 2; ++i )
      {
        filler.push_back( empty_block_on( at( block_num - 1 ), "filler" + std::to_string( i ) ) );
        push_unchecked( filler.back() );
      }

    const auto needed = empty_block_on( at( 6 ), "needed" );
    push_unchecked( needed );
    BOOST_CHECK( !known( oldest_leaf ) );
    BOOST_CHECK( !known( built_on ) );
    BOOST_CHECK( known( filler.front() ) );

    const auto child = empty_block_on( needed->get_block_id(), "child" );
    push_unchecked( child );
    BOOST_CHECK( known( needed ) );
    BOOST_CHECK( known( filler.front() ) );

    // the first MAX_UNCHECKED_BLOCKS_PER_HEIGHT filler blocks are at height 10
    const auto at_full_height = empty_block_on( at( 9 ), "newcomer" );
    push_unchecked( at_full_height );
    BOOST_CHECK( !known( filler[ 0 ] ) );
    for( uint32_t i = 1; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
      BOOST_CHECK( known( filler[ i ] ) );
    for( const auto& block : { needed, child } )
      BOOST_CHECK( known( block ) );
    for( size_t i = fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; i < filler.size(); ++i )
      BOOST_CHECK( known( filler[ i ] ) );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// At one height, an unchecked block a checked block builds on, and one a checked block builds on through an unchecked
/// block, keep their places against the unchecked blocks stored after them, while the unchecked blocks no checked block
/// builds on make room, the oldest first, each with the unchecked block built on it. Once a checked block builds on
/// each unchecked block there, a new one is dropped.
BOOST_AUTO_TEST_CASE( fork_database_keeps_unchecked_blocks_checked_blocks_build_on )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    fork_database fork_db;
    fork_db.start_block( root );
    while( main_branch.size() < 11 )
    {
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
      fork_db.push_block( main_branch.back() );
    }
    const block_id_type parent = main_branch[ 4 ]->get_block_id();
    const auto known = [&]( const std::shared_ptr<full_block_type>& block ) { return fork_db.is_known_block( block->get_block_id() ); };
    const auto push = [&]( const std::shared_ptr<full_block_type>& block, bool unchecked )
    {
      BOOST_REQUIRE( fork_db.push_block( block, unchecked ) );
      BOOST_REQUIRE_EQUAL( fork_db.is_unchecked_block( block->get_block_id() ), unchecked );
    };
    const auto checked_on = [&]( const std::shared_ptr<full_block_type>& block )
    {
      push( empty_block_on( block->get_block_id(), "checked" ), false );
    };

    // the oldest at their height
    const auto carried = empty_block_on( parent, "carried" );
    push( carried, true );
    checked_on( carried );
    const auto carried_through = empty_block_on( parent, "carriedthrough" );
    push( carried_through, true );
    const auto between = empty_block_on( carried_through->get_block_id(), "between" );
    push( between, true );
    checked_on( between );
    std::vector< std::shared_ptr<full_block_type> > built_on_by_unchecked;
    for( uint32_t i = 0; i + 2 < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      built_on_by_unchecked.push_back( empty_block_on( parent, "builton" + std::to_string( i ) ) );
      push( built_on_by_unchecked.back(), true );
      built_on_by_unchecked.push_back( empty_block_on( built_on_by_unchecked.back()->get_block_id(), "leaf" + std::to_string( i ) ) );
      push( built_on_by_unchecked.back(), true );
    }

    std::vector< std::shared_ptr<full_block_type> > newcomers;
    for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      newcomers.push_back( empty_block_on( parent, "newcomer" + std::to_string( i ) ) );
      push( newcomers.back(), true );
    }
    for( const auto& block : built_on_by_unchecked )
      BOOST_CHECK( !known( block ) );
    for( const auto& block : { carried, carried_through, between } )
      BOOST_CHECK( known( block ) );
    for( uint32_t i = 0; i < newcomers.size(); ++i )
      BOOST_CHECK_EQUAL( known( newcomers[ i ] ), i >= newcomers.size() - 2 );

    checked_on( newcomers[ newcomers.size() - 2 ] );
    checked_on( newcomers.back() );
    const auto dropped = empty_block_on( parent, "dropped" );
    BOOST_CHECK( !fork_db.push_block( dropped, true ) );
    BOOST_CHECK( !known( dropped ) );
    for( const auto& block : { carried, carried_through, newcomers[ newcomers.size() - 2 ], newcomers.back() } )
      BOOST_CHECK( known( block ) );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// At one height at the bound of its unchecked blocks: an unchecked block a checked block of a witness outside the top
/// voted ones builds on is not backed by it and makes room for a new unchecked block; one a checked block of a top voted
/// witness builds on through an unchecked block stays. Held blocks stay while an unchecked block neither held nor backed
/// can make room; then the held block stored first makes room, the backed one staying.
BOOST_AUTO_TEST_CASE( fork_database_makes_room_by_backing_then_hold )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    fork_database fork_db;
    fork_db.start_block( root );
    while( main_branch.size() < 11 )
    {
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
      fork_db.push_block( main_branch.back() );
    }
    const block_id_type parent = main_branch[ 4 ]->get_block_id();
    const auto known = [&]( const std::shared_ptr<full_block_type>& block ) { return fork_db.is_known_block( block->get_block_id() ); };
    const auto push_unchecked = [&]( const std::shared_ptr<full_block_type>& block, bool held )
    {
      return fork_db.push_block( block, true, fork_database::link_check_type(), false, held ) != item_ptr();
    };
    const auto push_checked = [&]( const std::shared_ptr<full_block_type>& block, bool of_other_witness )
    {
      BOOST_REQUIRE( fork_db.push_block( block, false, fork_database::link_check_type(), of_other_witness ) );
    };

    const auto backed = empty_block_on( parent, "backed" );
    BOOST_REQUIRE( push_unchecked( backed, false ) );
    const auto between = empty_block_on( backed->get_block_id(), "between" );
    BOOST_REQUIRE( push_unchecked( between, false ) );
    push_checked( empty_block_on( between->get_block_id(), "topvoted" ), false );
    std::vector< std::shared_ptr<full_block_type> > held;
    for( uint32_t i = 0; i + 2 < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      held.push_back( empty_block_on( parent, "held" + std::to_string( i ) ) );
      BOOST_REQUIRE( push_unchecked( held.back(), true ) );
    }
    const auto pinned = empty_block_on( parent, "pinned" );
    BOOST_REQUIRE( push_unchecked( pinned, false ) );
    push_checked( empty_block_on( pinned->get_block_id(), "other" ), true );

    const auto newcomer = empty_block_on( parent, "newcomer" );
    BOOST_CHECK( push_unchecked( newcomer, false ) );
    BOOST_CHECK( !known( pinned ) );
    for( const auto& block : { backed, between, held.front(), held.back(), newcomer } )
      BOOST_CHECK( known( block ) );

    held.push_back( empty_block_on( parent, "heldlater" ) );
    BOOST_CHECK( push_unchecked( held.back(), true ) );
    BOOST_CHECK( !known( newcomer ) );
    for( const auto& block : held )
      BOOST_CHECK( known( block ) );

    const auto last = empty_block_on( parent, "last" );
    BOOST_CHECK( push_unchecked( last, false ) );
    BOOST_CHECK( !known( held.front() ) );
    for( const auto& block : { backed, between, held[ 1 ], held.back(), last } )
      BOOST_CHECK( known( block ) );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// Two heads of equal height that both reach the irreversibility threshold, at different block numbers: the head
/// and last irreversible block chosen don't depend on which of them arrived first.
BOOST_FIXTURE_TEST_CASE( last_irreversible_block_independent_of_arrival_order, clean_database_fixture )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    // produced by names outside the schedule, so the only approvals are the fast confirmations below
    const auto a2 = empty_block_on( root->get_block_id(), "producera" );
    const auto a3 = empty_block_on( a2->get_block_id(), "producera" );
    const auto b2 = empty_block_on( root->get_block_id(), "producerb" );
    const auto b3 = empty_block_on( b2->get_block_id(), "producerb" );

    const std::vector< const witness_object* > scheduled_witnesses = {
      &db->get_witness( "initminer1" ), &db->get_witness( "initminer2" ),
      &db->get_witness( "initminer3" ), &db->get_witness( "initminer4" ) };
    // branch a qualifies at block 3, branch b at block 2
    const std::map< account_name_type, block_id_type > fast_confirmations = {
      { "initminer1", a3->get_block_id() }, { "initminer2", a3->get_block_id() },
      { "initminer3", b2->get_block_id() }, { "initminer4", b2->get_block_id() } };
    const unsigned witnesses_required = 2;

    // the head visited first wins the tie
    const bool a_first = a3->get_block_id() < b3->get_block_id();
    const block_id_type expected_head = a_first ? a3->get_block_id() : b3->get_block_id();
    const uint32_t expected_last_irreversible = a_first ? 3 : 2;

    auto block_storage = block_storage_i::create_storage( LEGACY_SINGLE_FILE_BLOCK_LOG, theApp, *thread_pool );
    for( const auto& arrival_order : { std::vector{ a2, a3, b2, b3 }, std::vector{ b2, b3, a2, a3 } } )
    {
      sync_block_writer writer( *block_storage, *db, theApp );
      std::vector< std::shared_ptr< full_block_type > > blocks = { root };
      blocks.insert( blocks.end(), arrival_order.begin(), arrival_order.end() );
      for( const auto& block : blocks )
      {
        // a state head above every block keeps them all in the fork database without applying any; their producers
        // are not checked, as there is no state of their branch
        existing_block_flow_control block_ctrl( block );
        writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), block_id_type(),
                           database::skip_merkle_check | database::skip_witness_signature, nullptr, nullptr );
        BOOST_REQUIRE( block_ctrl.ignored() );
      }

      const auto result = writer.find_new_last_irreversible_block( scheduled_witnesses, fast_confirmations,
                                                                   witnesses_required, 1 );
      BOOST_REQUIRE( result );
      BOOST_CHECK_EQUAL( result->new_head_block->get_block_id().str(), expected_head.str() );
      BOOST_CHECK_EQUAL( result->new_last_irreversible_block_num, expected_last_irreversible );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

namespace
{
  /// A copy of @p genuine with the same header, and therefore the same id, but with a body that
  /// doesn't hash to the header's transaction_merkle_root
  std::shared_ptr<full_block_type> copy_with_corrupted_body( const std::shared_ptr<full_block_type>& genuine )
  {
    signed_block block = genuine->get_block();
    BOOST_REQUIRE( !block.transactions.empty() );
    block.transactions.front().ref_block_prefix ^= 1;
    std::shared_ptr<full_block_type> corrupted = full_block_type::create_from_signed_block( block );
    BOOST_REQUIRE( corrupted->get_block_id() == genuine->get_block_id() );
    BOOST_REQUIRE( corrupted->get_merkle_root() != corrupted->get_block_header().transaction_merkle_root );
    return corrupted;
  }

  /// Puts into the pending state of @p db a transaction creating account @p name
  void push_account_create( hive::plugins::chain::chain_plugin& chain, const database& db, const std::string& name,
                            const fc::ecc::private_key& key )
  {
    signed_transaction trx;
    account_create_operation cop;
    cop.new_account_name = name;
    cop.creator = HIVE_INIT_MINER_NAME;
    cop.owner = authority( 1, key.get_public_key(), 1 );
    cop.active = cop.owner;
    trx.operations.push_back( cop );
    trx.set_expiration( db.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain, trx, key );
  }

  /// Both nodes share blocks 1-10, then node 1 alone produces blocks 11 and 12.  Returns node 2's own block 11,
  /// which carries a transaction creating "alice"; for node 1 it is a block on a shorter side branch.
  std::shared_ptr<full_block_type> build_side_branch_block( database& db1, witness::block_producer& bp1,
                                                            database& db2, hive::plugins::chain::chain_plugin& chain_plugin2,
                                                            witness::block_producer& bp2, const fc::ecc::private_key& key )
  {
    for( uint32_t i = 0; i < 10; ++i )
    {
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1), key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin2, b );
    }
    for( uint32_t i = 0; i < 2; ++i )
      GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1), key, database::skip_nothing );
    push_account_create( chain_plugin2, db2, "alice", key );
    auto side_branch_block = GENERATE_BLOCK( bp2, db2.get_slot_time(3), db2.get_scheduled_witness(3), key, database::skip_nothing );
    BOOST_REQUIRE_EQUAL( db1.head_block_num(), 12u );
    BOOST_REQUIRE_EQUAL( side_branch_block->get_block_num(), 11u );
    BOOST_REQUIRE_EQUAL( side_branch_block->get_full_transactions().size(), 1u );
    return side_branch_block;
  }
}

/// A copy of a side-branch block with a genuine id but a wrong body must not be stored in fork_db: there it
/// would make the block look known, and the fork switch that later reaches it would fail.  The genuine copy
/// is still accepted and the switch to its branch succeeds.
BOOST_AUTO_TEST_CASE( corrupted_side_branch_block_is_rejected_before_fork_db )
{
  try {
    fc::temp_directory data_dir1( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    fc::temp_directory data_dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 );
    witness::block_producer bp2( chain_plugin2 );
    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );

    auto genuine = build_side_branch_block( db1, bp1, db2, chain_plugin2, bp2, init_account_priv_key );
    const block_id_type db1_tip = db1.head_block_id();

    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin1, copy_with_corrupted_body( genuine ) ), block_body_mismatch_exception );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( genuine->get_block_id() ) );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db1_tip );

    PUSH_BLOCK( chain_plugin1, genuine );
    BOOST_CHECK( fixture1.get_block_reader().is_known_block( genuine->get_block_id() ) );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db1_tip );

    for( uint32_t i = 0; i < 2; ++i )
    {
      auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1), init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin1, b );
    }
    BOOST_CHECK_EQUAL( db1.head_block_num(), 13u );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    BOOST_CHECK_EQUAL( db1.get_account( "alice" ).get_name(), "alice" );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// The same check applies to a block that would extend the head: it is rejected and fork_db doesn't change.
BOOST_AUTO_TEST_CASE( corrupted_block_on_top_of_head_is_rejected )
{
  try {
    fc::temp_directory data_dir1( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    fc::temp_directory data_dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 );
    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );

    for( uint32_t i = 0; i < 5; ++i )
    {
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1), init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin2, b );
    }
    push_account_create( chain_plugin1, db1, "alice", init_account_priv_key );
    auto genuine = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1), init_account_priv_key, database::skip_nothing );
    BOOST_REQUIRE_EQUAL( genuine->get_full_transactions().size(), 1u );
    const block_id_type db2_head = db2.head_block_id();

    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin2, copy_with_corrupted_body( genuine ) ), block_body_mismatch_exception );
    BOOST_CHECK( !fixture2.get_block_reader().is_known_block( genuine->get_block_id() ) );
    BOOST_CHECK_EQUAL( db2.head_block_id(), db2_head );
    BOOST_CHECK_EQUAL( fixture2.get_block_reader().head_block_id(), db2_head );

    PUSH_BLOCK( chain_plugin2, genuine );
    BOOST_CHECK_EQUAL( db2.head_block_id(), genuine->get_block_id() );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// During replay (skip_merkle_check) the body isn't compared with the header before the fork_db insert.
BOOST_AUTO_TEST_CASE( corrupted_block_is_not_checked_during_replay )
{
  try {
    fc::temp_directory data_dir1( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    fc::temp_directory data_dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 );
    witness::block_producer bp2( chain_plugin2 );
    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );

    auto genuine = build_side_branch_block( db1, bp1, db2, chain_plugin2, bp2, init_account_priv_key );

    PUSH_BLOCK( chain_plugin1, copy_with_corrupted_body( genuine ), database::skip_merkle_check );
    BOOST_CHECK( fixture1.get_block_reader().is_known_block( genuine->get_block_id() ) );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// A computed root recorded in get_shared_db_merkle() for its block number is accepted in place of the
/// header's root, as in database::_apply_block(); nothing else is.
BOOST_AUTO_TEST_CASE( known_bad_merkle_roots_are_acceptable )
{
  const checksum_type header_root( "1111111111111111111111111111111111111111" );
  const checksum_type other_root( "2222222222222222222222222222222222222222" );
  BOOST_REQUIRE( !get_shared_db_merkle().empty() );
  for( const auto& [ block_num, known_bad_root ] : get_shared_db_merkle() )
  {
    BOOST_CHECK( is_acceptable_merkle_root( block_num, header_root, known_bad_root ) );
    BOOST_CHECK( !is_acceptable_merkle_root( block_num, header_root, other_root ) );
    BOOST_CHECK( !is_acceptable_merkle_root( block_num + 1, header_root, known_bad_root ) );
  }
  BOOST_CHECK( is_acceptable_merkle_root( 5, header_root, header_root ) );
  BOOST_CHECK( !is_acceptable_merkle_root( 5, header_root, other_root ) );
}

namespace
{
  /// A block in its serialized form: @p header, then the transaction count @p claimed_count, then @p transactions
  /// (which may be fewer than the count claims)
  std::shared_ptr<full_block_type> block_claiming_transaction_count( const signed_block_header& header, uint32_t claimed_count,
                                                                     const std::vector<signed_transaction>& transactions )
  {
    std::vector<char> bytes = fc::raw::pack_to_vector( header );
    const std::vector<char> count = fc::raw::pack_to_vector( fc::unsigned_int( claimed_count ) );
    bytes.insert( bytes.end(), count.begin(), count.end() );
    for( const signed_transaction& trx : transactions )
    {
      const std::vector<char> packed = fc::raw::pack_to_vector( trx );
      bytes.insert( bytes.end(), packed.begin(), packed.end() );
    }
    std::unique_ptr<char[]> raw_bytes( new char[ bytes.size() ] );
    memcpy( raw_bytes.get(), bytes.data(), bytes.size() );
    return full_block_type::create_from_uncompressed_block_data( std::move( raw_bytes ), bytes.size() );
  }
}

/// The transaction count of a block is checked against the bytes that follow it before anything is sized from
/// it; a block made of the smallest possible transactions still decodes.
BOOST_AUTO_TEST_CASE( transaction_count_is_checked_against_block_size )
{
  try {
    signed_block_header header;
    header.witness = HIVE_INIT_MINER_NAME;
    const std::vector<signed_transaction> smallest_transactions( 10 );
    BOOST_REQUIRE_EQUAL( fc::raw::pack_size( smallest_transactions.front() ), 13u );

    const auto exact = block_claiming_transaction_count( header, 10, smallest_transactions );
    BOOST_CHECK_EQUAL( exact->get_block().transactions.size(), 10u );
    BOOST_CHECK_EQUAL( exact->get_full_transactions().size(), 10u );

    const auto one_more_than_fits = block_claiming_transaction_count( header, 11, smallest_transactions );
    BOOST_CHECK_THROW( one_more_than_fits->get_block(), fc::assert_exception );

    const auto largest_count = block_claiming_transaction_count( header, std::numeric_limits<uint32_t>::max(), {} );
    BOOST_CHECK_THROW( largest_count->get_block(), fc::assert_exception );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( switch_forks_undo_create )
{
  try {
    fc::temp_directory dir1( hive::utilities::temp_directory_path() ),
                  dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 ),
                    bp2( chain_plugin2 );

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    public_key_type init_account_pub_key  = init_account_priv_key.get_public_key();
    db1.get_index< account_index >();

    {
      //Generate an empty block, because `runtime_expiration` for every transaction is set only when `head_block_num() > 0`
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin1, b );
    }
    {
      //Generate an empty block, because `runtime_expiration` for every transaction is set only when `head_block_num() > 0`
      auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin2, b );
    }

    //*
    signed_transaction trx;
    account_create_operation cop;
    cop.new_account_name = "alice";
    cop.creator = HIVE_INIT_MINER_NAME;
    cop.owner = authority(1, init_account_pub_key, 1);
    cop.active = cop.owner;
    cop.posting = cop.owner;
    trx.operations.push_back(cop);
    transfer_to_vesting_operation tvop;
    tvop.from = HIVE_INIT_MINER_NAME;
    tvop.to = "alice";
    tvop.amount = ASSET( "1000.000 TESTS" );
    trx.operations.push_back(tvop);
    trx.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx, init_account_priv_key );
    //*/
    // alice's comment and witness are created on the fork that gets abandoned, then again on the winning one
    signed_transaction trx2;
    comment_operation comment_op;
    comment_op.author = "alice";
    comment_op.permlink = "forked";
    comment_op.parent_permlink = "test";
    comment_op.title = "forked";
    comment_op.body = "forked";
    trx2.operations.push_back(comment_op);
    trx2.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx2, init_account_priv_key );
    signed_transaction trx3;
    witness_update_operation wop;
    wop.owner = "alice";
    wop.url = "http://alice.witness";
    wop.block_signing_key = init_account_pub_key;
    wop.fee = ASSET( "0.000 TESTS" );
    trx3.operations.push_back(wop);
    trx3.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx3, init_account_priv_key );
    // generate blocks
    // db1 : A
    // db2 : B C D

    auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );

    auto alice_id = db1.get_account( "alice" ).get_id();
    BOOST_CHECK_EQUAL( db1.get(alice_id).get_name(), "alice" );
    const auto alice_comment_id = db1.get_comment( alice_id, std::string( "forked" ) )->get_id();
    const auto alice_witness_id = db1.get_witness( "alice" ).get_id();

    b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    PUSH_BLOCK( chain_plugin1, b );
    b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    PUSH_BLOCK( chain_plugin1, b );
    HIVE_REQUIRE_THROW(db2.get(alice_id), std::exception);
    db1.get(alice_id); /// it should be included in the pending state
    db1.clear_pending(); // clear it so that we can verify it was properly removed from pending state.
    HIVE_REQUIRE_THROW(db1.get(alice_id), std::exception);
    BOOST_CHECK( db1.find_account( "alice" ) == nullptr );
    BOOST_CHECK( !db1.find_comment( alice_id, std::string( "forked" ) ) );
    BOOST_CHECK( db1.find_witness( "alice" ) == nullptr );

    PUSH_TX( chain_plugin2, trx, init_account_priv_key );
    PUSH_TX( chain_plugin2, trx2, init_account_priv_key );
    PUSH_TX( chain_plugin2, trx3, init_account_priv_key );

    b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    PUSH_BLOCK( chain_plugin1, b );

    BOOST_CHECK_EQUAL( db1.get(alice_id).get_name(), "alice" );
    BOOST_CHECK_EQUAL( db2.get(alice_id).get_name(), "alice" );
    BOOST_CHECK( db1.get_account( "alice" ).get_id() == alice_id );
    BOOST_CHECK( db2.get_account( "alice" ).get_id() == alice_id );
    for( const database* db : { &db1, &db2 } )
    {
      BOOST_CHECK( db->get_comment( alice_id, std::string( "forked" ) )->get_id() == alice_comment_id );
      BOOST_CHECK( db->get_witness( "alice" ).get_id() == alice_witness_id );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

namespace
{
  template< typename MultiIndex >
  void require_indexes_consistent_and_equal( const database& db1, const database& db2 )
  {
    const auto& objects1 = db1.get_index< MultiIndex >().indicies();
    const auto& objects2 = db2.get_index< MultiIndex >().indicies();
    BOOST_REQUIRE( indexes_are_consistent( objects1 ) );
    BOOST_REQUIRE( indexes_are_consistent( objects2 ) );
    BOOST_REQUIRE_EQUAL( objects1.size(), objects2.size() );
    for( auto it1 = objects1.begin(), it2 = objects2.begin(); it1 != objects1.end(); ++it1, ++it2 )
      BOOST_REQUIRE( same_index_keys( objects1, *it1, *it2 ) );
  }
}

BOOST_AUTO_TEST_CASE( switch_forks_undo_modify_keys )
{
  try {
    fc::temp_directory dir1( hive::utilities::temp_directory_path() ),
                  dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 ),
                    bp2( chain_plugin2 );

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );

    {
      //Generate an empty block, because `runtime_expiration` for every transaction is set only when `head_block_num() > 0`
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin2, b );
    }

    const auto temp_id = db1.get_account( HIVE_TEMP_ACCOUNT ).get_id();
    const auto old_expiration = db1.get_account( HIVE_INIT_MINER_NAME ).get_governance_vote_expiration_ts();
    const auto old_balance = db1.get_account( HIVE_TEMP_ACCOUNT ).get_hive_balance().amount;

    // modifies of initminer that change keys (proxy, governance vote expiration) and that change none (balance, RC)
    signed_transaction trx;
    account_witness_proxy_operation proxy_op;
    proxy_op.account = HIVE_INIT_MINER_NAME;
    proxy_op.proxy = HIVE_TEMP_ACCOUNT;
    trx.operations.push_back( proxy_op );
    transfer_operation transfer_op;
    transfer_op.from = HIVE_INIT_MINER_NAME;
    transfer_op.to = HIVE_TEMP_ACCOUNT;
    transfer_op.amount = asset( 1000, HIVE_SYMBOL );
    trx.operations.push_back( transfer_op );
    trx.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx, init_account_priv_key );

    // db1 : A, db2 : B C
    GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    BOOST_REQUIRE( db1.get_account( HIVE_INIT_MINER_NAME ).get_proxy() == temp_id );
    BOOST_REQUIRE( db1.get_account( HIVE_TEMP_ACCOUNT ).get_hive_balance().amount == old_balance + transfer_op.amount.amount );
    BOOST_REQUIRE( every_index_finds( db1.get_index< account_index >().indicies(), db1.get_account( HIVE_INIT_MINER_NAME ) ) );
    BOOST_REQUIRE( indexes_are_consistent( db1.get_index< account_index >().indicies() ) );
    BOOST_REQUIRE( indexes_are_consistent( db1.get_index< witness_index >().indicies() ) );

    for( int i = 0; i < 2; ++i )
    {
      auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
      PUSH_BLOCK( chain_plugin1, b );
    }
    db1.clear_pending();
    BOOST_REQUIRE( db1.head_block_id() == db2.head_block_id() );

    BOOST_TEST_MESSAGE( "--- After the fork switch db1 has the keys of the winning fork" );
    const auto& initminer1 = db1.get_account( HIVE_INIT_MINER_NAME );
    BOOST_REQUIRE( !initminer1.has_proxy() );
    BOOST_REQUIRE( initminer1.get_governance_vote_expiration_ts() == old_expiration );
    BOOST_REQUIRE( db1.get_account( HIVE_TEMP_ACCOUNT ).get_hive_balance().amount == old_balance );
    require_indexes_consistent_and_equal< account_index >( db1, db2 );
    require_indexes_consistent_and_equal< witness_index >( db1, db2 );

    BOOST_TEST_MESSAGE( "--- The modifies applied again on the winning fork" );
    PUSH_TX( chain_plugin2, trx, init_account_priv_key );
    auto b = GENERATE_BLOCK( bp2, db2.get_slot_time(1), db2.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    PUSH_BLOCK( chain_plugin1, b );
    db1.clear_pending();
    BOOST_REQUIRE( db1.get_account( HIVE_INIT_MINER_NAME ).get_proxy() == temp_id );
    const auto& by_proxy_idx = db1.get_index< account_index, by_proxy >();
    BOOST_REQUIRE( &*by_proxy_idx.find( boost::make_tuple( temp_id, account_name_type( HIVE_INIT_MINER_NAME ) ) ) ==
      &db1.get_account( HIVE_INIT_MINER_NAME ) );
    require_indexes_consistent_and_equal< account_index >( db1, db2 );
    require_indexes_consistent_and_equal< witness_index >( db1, db2 );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

namespace
{ 
  __attribute__((unused))
  void dump_witnesses(std::string_view label, const hive::chain::database& db)
  {
    const witness_schedule_object& wso_for_irreversibility = db.get_witness_schedule_object_for_irreversibility();
    BOOST_TEST_MESSAGE(label << ": head block #" << db.head_block_num() << ", " << (int)wso_for_irreversibility.num_scheduled_witnesses << " scheduled witnesses");

    const auto fast_confirming_witnesses = boost::make_iterator_range(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                                                      wso_for_irreversibility.current_shuffled_witnesses.begin() + 
                                                                      wso_for_irreversibility.num_scheduled_witnesses);
    std::ostringstream wits;
    bool first = true;
    for (const account_name_type& fast_confirming_witness : fast_confirming_witnesses)
    {
      wits << (first ? "" : ", ") << fast_confirming_witness;
      first = false;
    }
    BOOST_TEST_MESSAGE(label << ": witnesses: " << wits.str());
  }

  __attribute__((unused))
  void dump_blocks(std::string_view label, const hive::chain::database& db,
                   const block_read_i& block_reader)
  {
    BOOST_TEST_MESSAGE(label << ": last_irrevresible_block: " << db.get_last_irreversible_block_num());
    for (uint32_t block_num = 1; block_num <= db.head_block_num(); ++block_num)
    {
      std::shared_ptr<full_block_type> block = block_reader.get_block_by_number(block_num);
      BOOST_TEST_MESSAGE(label << ": block #" << block->get_block_num() << 
                         ", id " << block->get_block_id().str() << 
                         " generated by " << block->get_block_header().witness);
    }
  }
}

#define SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( SUFFIX ) \
  clean_database_fixture fixture ## SUFFIX( \
    database_fixture::shared_file_size_big, \
    fc::optional<uint32_t>(), \
    false /*init_ah_plugin*/ ); \
  database& db ## SUFFIX = *(fixture ## SUFFIX.db);

// Normally, the only thing that will cause the blockchain to switch to a different for
// is if the new fork is longer than the current fork.  But with the fast-confirmation
// transactions, if we find that a supermajority of witnesses support a different fork
// from our own, and the fork is the same length as our current fork, we should switch.
//
// This test creates a fork between the database controlled by the fixture and a second
// database, manually passing blocks and transactions between the two similar to how
// a flaky network might.
// We'll assume this is a case where a single witness (on db2) gets disconnected from 
// the network, while the other 20 witnesses remain connected (on db1)
BOOST_AUTO_TEST_CASE(switch_forks_using_fast_confirm)
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();

    fc::ecc::private_key init_account_priv_key = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")));

    BOOST_TEST_MESSAGE("Generating several rounds of blocks to allow our real witnesses to become active");
    BOOST_TEST_MESSAGE("db1 head_block_num = " << db1.head_block_num());
    fixture1.generate_blocks(63);
    // dump_witnesses("db1", *db);
     dump_blocks("db1", db1, fixture1.get_block_reader());
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), 65);

    fc::temp_directory dir2(hive::utilities::temp_directory_path());
    // create a second, empty, database that we will first bring in sync with the 
    // fixture's database, then we will trigger a fork and test how it resolves.
    // we'll call the fixture's database "db1"
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );

    BOOST_TEST_MESSAGE("db2 head_block_num = " << db2.head_block_num());
    // dump_witnesses("db2", db2);
    // dump_blocks("db2", db2);

    BOOST_TEST_MESSAGE("Copying initial blocks generated in db1 to db2");
    for (uint32_t block_num = 1; block_num <= db1.head_block_num(); ++block_num)
    {
      std::shared_ptr<full_block_type> block = fixture1.get_block_reader().get_block_by_number(block_num);
      PUSH_BLOCK(chain_plugin2, block);
      // the fixture applies the hardforks to db1 after block 1, do the same thing to db2 here
      if (block_num == 1)
        db2.set_hardfork(26);
    }

    BOOST_TEST_MESSAGE("db2 head_block_num = " << db2.head_block_num());
    BOOST_REQUIRE_EQUAL(db1.head_block_id(), db2.head_block_id());
    BOOST_TEST_MESSAGE("db: head block is " << db1.head_block_id().str());
    BOOST_TEST_MESSAGE("db1 head_block_num = " << db1.head_block_num());
    // dump_witnesses("db2", db2);
    // dump_blocks("db2", db2);
    BOOST_TEST_MESSAGE("db2 last_irreversible_block is " << db2.get_last_irreversible_block_num());

    // db1 and db2 are now in sync, but their last_irreversible should be about 15 blocks old.  Go ahead and
    // use fast-confirms to bring the last_irreversible up to the current head block.
    // (this isn't strictly necessary to achieve the goal of this test case, but it's probably more 
    // representative of how the blockchains will look in real life)
    {
      BOOST_TEST_MESSAGE("Broadcasting fast-confirm transactions for all blocks " << db2.get_last_irreversible_block_num());
      const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
      const auto fast_confirming_witnesses = boost::make_iterator_range(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                                                        wso_for_irreversibility.current_shuffled_witnesses.begin() + 
                                                                        wso_for_irreversibility.num_scheduled_witnesses);
      std::shared_ptr<full_block_type> full_head_block = fixture1.get_block_reader().get_block_by_number(db1.head_block_num());
      const account_name_type witness_for_head_block = full_head_block->get_block_header().witness;
      for (const account_name_type& fast_confirming_witness : fast_confirming_witnesses)
        if (fast_confirming_witness != witness_for_head_block) // the wit that generated the block doesn't fast-confirm their own block
        {
          BOOST_TEST_MESSAGE("Confirming head block with witness " << fast_confirming_witness);
          witness_block_approve_operation fast_confirm_op;
          fast_confirm_op.witness = fast_confirming_witness;
          fast_confirm_op.block_id = full_head_block->get_block_id();
          fixture1.push_transaction(fast_confirm_op, init_account_priv_key);

          signed_transaction trx;
          trx.operations.push_back(fast_confirm_op);
          trx.set_expiration(db2.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION);
          PUSH_TX(chain_plugin2, trx, init_account_priv_key);
        }
    }
    BOOST_REQUIRE_EQUAL(db1.get_last_irreversible_block_num(), db1.head_block_num());
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), db2.head_block_num());

    // fork.  db2 will generate the next block, but we won't propagate it.
    // then db1 will generate the a block at the same height.
    BOOST_TEST_MESSAGE("Simulating a fork by generating a block in db2 that won't be shared with db1");
    witness::block_producer block_producer2( chain_plugin2 );
    const fc::time_point_sec head_block_time = db2.head_block_time();
    const fc::time_point_sec orphan_slot_time = head_block_time + HIVE_BLOCK_INTERVAL;
    const fc::time_point_sec real_slot_time = orphan_slot_time + HIVE_BLOCK_INTERVAL;
    BOOST_TEST_MESSAGE("head block time is " << head_block_time << ", orphan block time will be " << orphan_slot_time);
    const uint32_t orphan_slot_num = db2.get_slot_at_time(orphan_slot_time);
    const uint32_t real_slot_num = db2.get_slot_at_time(real_slot_time);
    BOOST_TEST_MESSAGE("head slot num is " << db2.get_slot_at_time(head_block_time) << ", orphan slot num will be " << orphan_slot_num);
    BOOST_TEST_MESSAGE("On db1 blockchain, we'll skip the block that should have been produced at time " << orphan_slot_time << 
                       " by " << db2.get_scheduled_witness(orphan_slot_num) << ", and instead produce the block at time " <<
                       real_slot_time << " with " << db2.get_scheduled_witness(real_slot_num));
    std::shared_ptr<full_block_type> orphan_block = GENERATE_BLOCK(block_producer2, 
                                                                   orphan_slot_time, 
                                                                   db2.get_scheduled_witness(orphan_slot_num), 
                                                                   init_account_priv_key, database::skip_nothing);
    BOOST_TEST_MESSAGE("Generated block #" << orphan_block->get_block_num() << " with id " << orphan_block->get_block_id().str() <<
                       " generated by witness " << orphan_block->get_block_header().witness << ", pushing to db2");
    PUSH_BLOCK(chain_plugin2, orphan_block);
    BOOST_REQUIRE_EQUAL(orphan_block->get_block_num(), db2.head_block_num());
    BOOST_REQUIRE_EQUAL(orphan_block->get_block_id(), db2.head_block_id());
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), db2.head_block_num() - 1);
    BOOST_REQUIRE_EQUAL(orphan_block->get_block_header().timestamp, orphan_slot_time);

    BOOST_TEST_MESSAGE("Creating the other side of the fork by generating a block in db1 that doesn't include db2's head block");
    db2.get_scheduled_witness(db2.head_block_num() + 1), 
    fixture1.generate_block(0, init_account_priv_key, 1 /* <-- skip one block */);
    std::shared_ptr<full_block_type> real_block = fixture1.get_block_reader().get_block_by_number(db1.head_block_num());
    BOOST_TEST_MESSAGE("Generated block #" << real_block->get_block_num() << " with id " << real_block->get_block_id().str() <<
                       " generated by witness " << real_block->get_block_header().witness << ", pushed to db1");
    BOOST_REQUIRE_EQUAL(real_block->get_block_num(), orphan_block->get_block_num());
    BOOST_REQUIRE_EQUAL(real_block->get_block_header().timestamp, real_slot_time);
    BOOST_REQUIRE_NE(orphan_block->get_block_id(), real_block->get_block_id());
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), db2.head_block_num());
    BOOST_REQUIRE_NE(db1.head_block_id(), db2.head_block_id());

    // reconnect
    BOOST_TEST_MESSAGE("Reconnecting the two networks");
    PUSH_BLOCK(chain_plugin1, orphan_block);
    PUSH_BLOCK(chain_plugin2, real_block);
    // nothing should happen yet
    BOOST_REQUIRE_EQUAL(orphan_block->get_block_id(), db2.head_block_id());
    BOOST_REQUIRE_EQUAL(real_block->get_block_id(), db1.head_block_id());

    // now let db2 see the fast-confirm messages of all the 20 other witnesses that were on db1
    {
      BOOST_TEST_MESSAGE("Broadcasting fast-confirm for the new non-orphan head block");
      const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
      const auto fast_confirming_witnesses = boost::make_iterator_range(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                                                        wso_for_irreversibility.current_shuffled_witnesses.begin() + 
                                                                        wso_for_irreversibility.num_scheduled_witnesses);
      const account_name_type witness_for_real_block = real_block->get_block_header().witness;
      const account_name_type witness_for_orphan_block = orphan_block->get_block_header().witness;
      for (const account_name_type& fast_confirming_witness : fast_confirming_witnesses)
        if (fast_confirming_witness != witness_for_real_block && // the wit that generated the block doesn't fast-confirm their own block
            fast_confirming_witness != witness_for_orphan_block) // and the wit from db2 won't, because his head is still the orphan block
        {
          BOOST_TEST_MESSAGE("Confirming real block with witness " << fast_confirming_witness);
          witness_block_approve_operation fast_confirm_op;
          fast_confirm_op.witness = fast_confirming_witness;
          fast_confirm_op.block_id = real_block->get_block_id();
          fixture1.push_transaction(fast_confirm_op, init_account_priv_key);

          signed_transaction trx;
          trx.operations.push_back(fast_confirm_op);
          trx.set_expiration(db2.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION);
          PUSH_TX(chain_plugin2, trx, init_account_priv_key);
        }
    }

    BOOST_TEST_MESSAGE("Verifying that the forked node rejoins after receiving fast confirmations, even though the new chain isn't longer");
    BOOST_REQUIRE_EQUAL(db1.get_last_irreversible_block_num(), db1.head_block_num());
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), db2.head_block_num());
    BOOST_REQUIRE_EQUAL(db1.head_block_id(), db2.head_block_id());
    BOOST_REQUIRE_EQUAL(real_block->get_block_id(), db1.head_block_id());
  }
  catch (const fc::exception& e)
  {
    edump((e));
    throw;
  }
}

// A fast-confirm for a block far above the head that this node doesn't hold is refused: stored, it would stand for
// the witness's vote, and six such approvals would hold the last irreversible block back (16 of 21 votes are needed).
BOOST_AUTO_TEST_CASE(fast_confirm_of_unknown_block_far_above_head_is_refused)
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    fc::ecc::private_key init_account_priv_key = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")));
    fixture1.generate_blocks(63); // let the real witnesses become active
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), 65);

    const auto unknown_block_id = [](uint32_t block_num) {
      block_id_type id = fc::ripemd160::hash(std::string("not a block of this chain"));
      id._hash[0] = fc::endian_reverse_u32(block_num);
      return id;
    };
    const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
    BOOST_REQUIRE_GE(wso_for_irreversibility.num_scheduled_witnesses, 6);
    for (int i = 0; i < 6; ++i)
    {
      witness_block_approve_operation fast_confirm_op;
      fast_confirm_op.witness = wso_for_irreversibility.current_shuffled_witnesses[i];
      fast_confirm_op.block_id = unknown_block_id(0xFFFFFFFFu); // the highest block number
      BOOST_CHECK_THROW(fixture1.push_transaction(fast_confirm_op, init_account_priv_key), fc::exception);
    }

    // an approval of a block just above the head is kept (its block may simply not have arrived yet)
    witness_block_approve_operation near_op;
    near_op.witness = wso_for_irreversibility.current_shuffled_witnesses[0];
    near_op.block_id = unknown_block_id(db1.head_block_num() + 1);
    fixture1.push_transaction(near_op, init_account_priv_key);

    const uint32_t last_irreversible_before = db1.get_last_irreversible_block_num();
    fixture1.generate_blocks(2 * HIVE_MAX_WITNESSES);
    BOOST_CHECK_GE(db1.get_last_irreversible_block_num(), last_irreversible_before + HIVE_MAX_WITNESSES);
  }
  catch (fc::exception& e)
  {
    edump((e.to_detail_string()));
    throw;
  }
}

// A fast-confirm that can't change anything (from a witness off the schedule, for a block already irreversible, or not
// newer than the approval recorded for its witness) is ignored, so not relayed, before any key is recovered from it.
// One that is not one operation with one signature in at most max_fast_confirm_transaction_size bytes is refused before
// that too, by an exception that doesn't carry the transaction.  One for a block a few above the head is recorded.
BOOST_AUTO_TEST_CASE(fast_confirm_checked_before_key_recovery)
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    fc::ecc::private_key init_account_priv_key = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")));
    fixture1.generate_blocks(63); // let the real witnesses become active
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), 65);
    const uint32_t last_irreversible = db1.get_last_irreversible_block_num();
    BOOST_REQUIRE_GT(last_irreversible, 0u);
    BOOST_REQUIRE_LT(last_irreversible, db1.head_block_num());

    const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
    BOOST_REQUIRE_GE(wso_for_irreversibility.num_scheduled_witnesses, 4);
    const account_name_type first = wso_for_irreversibility.current_shuffled_witnesses[0];
    const account_name_type second = wso_for_irreversibility.current_shuffled_witnesses[1];
    const account_name_type third = wso_for_irreversibility.current_shuffled_witnesses[2];
    const account_name_type fourth = wso_for_irreversibility.current_shuffled_witnesses[3];

    uint32_t transactions_built = 0; // each one expires a second before the one built before it, so they differ
    const auto approval = [&](const account_name_type& witness, const block_id_type& block_id,
                              const std::vector<fc::ecc::private_key>& keys, size_t operations = 1) {
      witness_block_approve_operation op;
      op.witness = witness;
      op.block_id = block_id;
      signed_transaction trx;
      trx.set_expiration(db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION - ++transactions_built);
      for (size_t i = 0; i < operations; ++i)
        trx.operations.push_back(op);
      // signed without keeping the signers' keys, so validation recovers them as for one received
      full_transaction_ptr full_transaction = full_transaction_type::create_from_signed_transaction(trx, hive::protocol::pack_type::hf26, false);
      full_transaction->sign_transaction(keys, db1.get_chain_id(), hive::protocol::pack_type::hf26);
      return full_transaction;
    };
    const auto recovered = []() { return full_transaction_type::get_number_of_signatures_recovered(); };
    const std::vector<fc::ecc::private_key> one_key{ init_account_priv_key };
    const block_id_type head = db1.head_block_id();

    uint64_t recovered_before = recovered();
    BOOST_CHECK(chain_plugin1.push_transaction(approval(first, head, one_key)));
    BOOST_CHECK_EQUAL(recovered() - recovered_before, 1u);

    recovered_before = recovered();
    BOOST_CHECK(!chain_plugin1.push_transaction(approval(first, head, one_key)));
    BOOST_CHECK(!chain_plugin1.push_transaction(approval("nobody", head, one_key)));
    const block_id_type irreversible = fixture1.get_block_reader().get_block_by_number(last_irreversible)->get_block_id();
    BOOST_CHECK(!chain_plugin1.push_transaction(approval(second, irreversible, one_key)));
    BOOST_CHECK_EQUAL(recovered(), recovered_before);

    block_id_type not_yet_arrived = fc::ripemd160::hash(std::string("not a block of this chain yet"));
    not_yet_arrived._hash[0] = fc::endian_reverse_u32(db1.head_block_num() + 2);
    recovered_before = recovered();
    BOOST_CHECK(chain_plugin1.push_transaction(approval(third, not_yet_arrived, one_key)));
    BOOST_CHECK_EQUAL(recovered() - recovered_before, 1u);
    recovered_before = recovered();
    BOOST_CHECK(!chain_plugin1.push_transaction(approval(third, not_yet_arrived, one_key)));
    BOOST_CHECK_EQUAL(recovered(), recovered_before);

    std::vector<fc::ecc::private_key> many_keys;
    for (int i = 0; i < 16; ++i)
      many_keys.push_back(fc::ecc::private_key::regenerate(fc::sha256::hash("signer " + std::to_string(i))));
    const std::vector<full_transaction_ptr> malformed{ approval(fourth, head, { init_account_priv_key, many_keys.front() }),
                                                       approval(fourth, head, one_key, 2),
                                                       approval(fourth, head, many_keys) };
    BOOST_REQUIRE_GT(malformed.back()->get_transaction_size(), max_fast_confirm_transaction_size);
    for (const full_transaction_ptr& refused : malformed)
    {
      recovered_before = recovered();
      bool thrown = false;
      try
      {
        chain_plugin1.push_transaction(refused);
      }
      catch (const fc::exception& e)
      {
        thrown = true;
        const std::string signature = fc::json::to_string(fc::variant(refused->get_transaction().signatures.front()));
        BOOST_CHECK(e.to_detail_string().find(signature.substr(1, signature.size() - 2)) == std::string::npos);
      }
      BOOST_CHECK(thrown);
      BOOST_CHECK_EQUAL(recovered(), recovered_before);
    }
  }
  catch (fc::exception& e)
  {
    edump((e.to_detail_string()));
    throw;
  }
}

// A transaction not in a block that carries more signatures than the authorities it requires can use
// (max_pending_transaction_signatures()) is refused before any key is recovered, by an exception that doesn't carry it.
// One with as many is taken, and so is a multisig of as many keys as one authority holds.  The refused one is accepted in
// a block: there the authority check alone judges it, and redundant signatures are allowed
BOOST_FIXTURE_TEST_CASE( pending_signature_count_bounded_before_key_recovery, clean_database_fixture )
{
  try
  {
    ACTORS( HIVE_asset( 10'000'000 ), (alice) );
    fund( "alice", HIVE_asset( 10'000 ) );
    std::vector< fc::ecc::private_key > multisig_keys;
    authority multisig;
    multisig.weight_threshold = HIVE_MAX_AUTHORITY_MEMBERSHIP;
    for( int i = 0; i < HIVE_MAX_AUTHORITY_MEMBERSHIP; ++i )
    {
      multisig_keys.push_back( fc::ecc::private_key::regenerate( fc::sha256::hash( "multisig key " + std::to_string( i ) ) ) );
      multisig.add_authority( multisig_keys.back().get_public_key(), 1 );
    }
    account_update_operation update;
    update.account = "alice";
    update.active = multisig;
    update.memo_key = alice_private_key.get_public_key();
    push_transaction( update, alice_private_key );
    generate_block();
    // room for a transaction of a few thousand signatures, set after the last block a witness schedule update could
    // reset it in, and before pending holds anything that would undo it
    db->modify( db->get_dynamic_global_properties(), [&]( dynamic_global_property_object& gpo )
    {
      gpo.set_maximum_block_size( HIVE_MAX_BLOCK_SIZE );
    });

    uint32_t transactions_built = 0; // each one expires a second before the one built before it, so they differ
    const auto transfer = [&]( const account_name_type& from, const std::vector< fc::ecc::private_key >& keys )
    {
      transfer_operation op;
      op.from = from;
      op.to = HIVE_INIT_MINER_NAME;
      op.amount = ASSET( "0.001 TESTS" );
      signed_transaction tx;
      tx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION - ++transactions_built );
      tx.set_reference_block( db->head_block_id() );
      tx.operations.push_back( op );
      // signed without keeping the signers' keys, so validation recovers them as for one received
      full_transaction_ptr full_transaction = full_transaction_type::create_from_signed_transaction( tx, hive::protocol::pack_type::hf26, false );
      full_transaction->sign_transaction( keys, db->get_chain_id(), hive::protocol::pack_type::hf26 );
      return full_transaction;
    };
    const auto recovered = []() { return full_transaction_type::get_number_of_signatures_recovered(); };

    uint64_t recovered_before = recovered();
    get_chain_plugin().push_transaction( transfer( "alice", multisig_keys ), 0 );
    BOOST_CHECK_EQUAL( recovered() - recovered_before, multisig_keys.size() );

    const size_t bound = max_pending_transaction_signatures( *transfer( HIVE_INIT_MINER_NAME, { init_account_priv_key } ) );
    BOOST_REQUIRE_EQUAL( bound, size_t( ( 1 + HIVE_MAX_SIG_CHECK_ACCOUNTS ) * HIVE_MAX_AUTHORITY_MEMBERSHIP ) );
    std::vector< fc::ecc::private_key > keys{ init_account_priv_key };
    for( size_t i = 1; i < bound; ++i )
      keys.push_back( fc::ecc::private_key::regenerate( fc::sha256::hash( "redundant signer " + std::to_string( i ) ) ) );
    recovered_before = recovered();
    get_chain_plugin().push_transaction( transfer( HIVE_INIT_MINER_NAME, keys ), 0 );
    BOOST_CHECK_EQUAL( recovered() - recovered_before, bound );

    keys.push_back( fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "one redundant signer too many" ) ) ) );
    const full_transaction_ptr over_bound = transfer( HIVE_INIT_MINER_NAME, keys );
    BOOST_REQUIRE_EQUAL( over_bound->get_transaction().signatures.size(), bound + 1 );
    BOOST_REQUIRE( !has_acceptable_pending_signature_count( *over_bound ) );
    recovered_before = recovered();
    bool thrown = false;
    try
    {
      get_chain_plugin().push_transaction( over_bound, 0 );
    }
    catch( const fc::exception& e )
    {
      thrown = true;
      const std::string signature = fc::json::to_string( fc::variant( over_bound->get_transaction().signatures.front() ) );
      BOOST_CHECK( e.to_detail_string().find( signature.substr( 1, signature.size() - 2 ) ) == std::string::npos );
    }
    BOOST_CHECK( thrown );
    BOOST_CHECK_EQUAL( recovered(), recovered_before );
    BOOST_CHECK( !db->is_known_transaction( over_bound->get_transaction_id() ) );

    block_header header;
    header.previous = db->head_block_id();
    header.timestamp = db->get_slot_time( 1 );
    header.witness = db->get_scheduled_witness( 1 );
    const uint32_t block_num = db->head_block_num() + 1;
    PUSH_BLOCK( get_chain_plugin(), header, { over_bound }, init_account_priv_key );
    BOOST_REQUIRE_EQUAL( db->head_block_num(), block_num );
    BOOST_CHECK( db->is_known_transaction( over_bound->get_transaction_id() ) );
    BOOST_CHECK_GE( recovered() - recovered_before, bound + 1 );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(fast_confirm_plus_out_of_order_blocks)
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();

    fc::ecc::private_key init_account_priv_key = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")));

    BOOST_TEST_MESSAGE("Generating several rounds of blocks to allow our real witnesses to become active");
    BOOST_TEST_MESSAGE("db1 head_block_num = " << db1.head_block_num());
    fixture1.generate_blocks(63);
    // dump_witnesses("db1", *db);
    // dump_blocks("db1", *db);
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), 65);

    fc::temp_directory dir2(hive::utilities::temp_directory_path());
    // create a second, empty, database that we will first bring in sync with the 
    // fixture's database, then we will trigger a fork and test how it resolves.
    // we'll call the fixture's database "db1"
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );


    BOOST_TEST_MESSAGE("db2 head_block_num = " << db2.head_block_num());
    // dump_witnesses("db2", db2);
    // dump_blocks("db2", db2);

    BOOST_TEST_MESSAGE("Copying initial blocks generated in db1 to db2");
    for (uint32_t block_num = 1; block_num <= db1.head_block_num(); ++block_num)
    {
      std::shared_ptr<full_block_type> block = fixture1.get_block_reader().get_block_by_number(block_num);
      PUSH_BLOCK(chain_plugin2, block);
      // the fixture applies the hardforks to db1 after block 1, do the same thing to db2 here
      if (block_num == 1)
        db2.set_hardfork(26);
    }

    BOOST_TEST_MESSAGE("db2 head_block_num = " << db2.head_block_num());
    BOOST_REQUIRE_EQUAL(db1.head_block_id(), db2.head_block_id());
    BOOST_TEST_MESSAGE("db: head block is " << db1.head_block_id().str());
    BOOST_TEST_MESSAGE("db1 head_block_num = " << db1.head_block_num());
    // dump_witnesses("db2", db2);
    // dump_blocks("db2", db2);
    BOOST_TEST_MESSAGE("db2 last_irreversible_block is " << db2.get_last_irreversible_block_num());

    // db1 and db2 are now in sync, but their last_irreversible should be about 15 blocks old.  Go ahead and
    // use fast-confirms to bring the last_irreversible up to the current head block.
    // (this isn't strictly necessary to achieve the goal of this test case, but it's probably more 
    // representative of how the blockchains will look in real life)
    {
      BOOST_TEST_MESSAGE("Broadcasting fast-confirm transactions for all blocks " << db2.get_last_irreversible_block_num());
      const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
      const auto fast_confirming_witnesses = boost::make_iterator_range(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                                                        wso_for_irreversibility.current_shuffled_witnesses.begin() + 
                                                                        wso_for_irreversibility.num_scheduled_witnesses);
      std::shared_ptr<full_block_type> full_head_block = fixture1.get_block_reader().get_block_by_number(db1.head_block_num());
      const account_name_type witness_for_head_block = full_head_block->get_block_header().witness;
      for (const account_name_type& fast_confirming_witness : fast_confirming_witnesses)
        if (fast_confirming_witness != witness_for_head_block) // the wit that generated the block doesn't fast-confirm their own block
        {
          BOOST_TEST_MESSAGE("Confirming head block with witness " << fast_confirming_witness);
          witness_block_approve_operation fast_confirm_op;
          fast_confirm_op.witness = fast_confirming_witness;
          fast_confirm_op.block_id = full_head_block->get_block_id();
          fixture1.push_transaction(fast_confirm_op, init_account_priv_key);

          signed_transaction trx;
          trx.operations.push_back(fast_confirm_op);
          trx.set_expiration(db2.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION);
          PUSH_TX(chain_plugin2, trx, init_account_priv_key);
        }
    }
    BOOST_REQUIRE_EQUAL(db1.get_last_irreversible_block_num(), db1.head_block_num());
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), db2.head_block_num());

    // now we want to create the next two blocks, but simulate the case where the blocks arrive
    // in the wrong order: i.e., we:
    // - receive all the fast-confirms for block 66
    // - we receive block 67
    // - we receive block 66

    // generate block 66 in db1, but don't propagate it to db2
    fixture1.generate_blocks(1);
    {
      BOOST_TEST_MESSAGE("Broadcasting fast-confirm transactions for block 66 for all witnesses " << db2.get_last_irreversible_block_num());
      const witness_schedule_object& wso_for_irreversibility = db1.get_witness_schedule_object_for_irreversibility();
      const auto fast_confirming_witnesses = boost::make_iterator_range(wso_for_irreversibility.current_shuffled_witnesses.begin(),
                                                                        wso_for_irreversibility.current_shuffled_witnesses.begin() + 
                                                                        wso_for_irreversibility.num_scheduled_witnesses);
      std::shared_ptr<full_block_type> full_head_block = fixture1.get_block_reader().get_block_by_number(db1.head_block_num());
      const account_name_type witness_for_head_block = full_head_block->get_block_header().witness;
      for (const account_name_type& fast_confirming_witness : fast_confirming_witnesses)
        if (fast_confirming_witness != witness_for_head_block) // the wit that generated the block doesn't fast-confirm their own block
        {
          BOOST_TEST_MESSAGE("Confirming block 66 with witness " << fast_confirming_witness);
          witness_block_approve_operation fast_confirm_op;
          fast_confirm_op.witness = fast_confirming_witness;
          fast_confirm_op.block_id = full_head_block->get_block_id();
          fixture1.push_transaction(fast_confirm_op, init_account_priv_key);

          // push the fast-confirms to db2, which doesn't yet have block 66
          signed_transaction trx;
          trx.operations.push_back(fast_confirm_op);
          trx.set_expiration(db2.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION);
          PUSH_TX(chain_plugin2, trx, init_account_priv_key);
        }
    }
    BOOST_REQUIRE_EQUAL(db1.head_block_num(), 66);
    BOOST_REQUIRE_EQUAL(db2.head_block_num(), 65);
    BOOST_REQUIRE_EQUAL(db1.get_last_irreversible_block_num(), 66);
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), 65);

    // generate block 67 in db1, propagate it to db2.  it will be pushed to the forkdb's unlinked index
    fixture1.generate_blocks(1);
    BOOST_REQUIRE_THROW(PUSH_BLOCK(chain_plugin2, fixture1.get_block_reader().get_block_by_number(67)), hive::chain::unlinkable_block_exception);

    // nothing should have changed
    BOOST_REQUIRE_EQUAL(db2.head_block_num(), 65);
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), 65);

    PUSH_BLOCK(chain_plugin2, fixture1.get_block_reader().get_block_by_number(66));

    // pushing block 66 has linked in block 67, so db2 should apply both blocks.  It already has the
    // fast-confirms for block 66, so it should become irreverisble immediately.
    BOOST_REQUIRE_EQUAL(db2.head_block_num(), 67);
    BOOST_REQUIRE_EQUAL(db2.get_last_irreversible_block_num(), 66);
  }
  catch (const fc::exception& e)
  {
    edump((e));
    throw;
  }
}

namespace
{
  /// Approves @p block in the name of every scheduled witness but its producer
  void approve_block( database_fixture& fixture, const database& db, const std::shared_ptr<full_block_type>& block,
                      const fc::ecc::private_key& key )
  {
    const witness_schedule_object& wso = db.get_witness_schedule_object_for_irreversibility();
    for( uint32_t i = 0; i < wso.num_scheduled_witnesses; ++i )
    {
      const account_name_type& witness = wso.current_shuffled_witnesses[ i ];
      if( witness == block->get_block_header().witness )
        continue;
      witness_block_approve_operation approve_op;
      approve_op.witness = witness;
      approve_op.block_id = block->get_block_id();
      fixture.push_transaction( approve_op, key );
    }
  }

  /// The head, last irreversible block and fork database head of a node
  struct chain_position
  {
    chain_position( const database& db, const block_read_i& reader )
      : head_id( db.head_block_id() ), head_num( db.head_block_num() ),
        last_irreversible( db.get_last_irreversible_block_num() ), fork_db_head_id( reader.head_block_id() ) {}

    void check_same( const database& db, const block_read_i& reader ) const
    {
      BOOST_CHECK_EQUAL( db.head_block_num(), head_num );
      BOOST_CHECK_EQUAL( db.head_block_id(), head_id );
      BOOST_CHECK_EQUAL( db.get_last_irreversible_block_num(), last_irreversible );
      BOOST_CHECK_EQUAL( reader.head_block_id(), fork_db_head_id );
    }

    block_id_type head_id;
    uint32_t head_num;
    uint32_t last_irreversible;
    block_id_type fork_db_head_id;
  };

  /// Generates blocks until the real witnesses are active (head #65) and makes the head irreversible.  Before that,
  /// puts @p sibling_count blocks at the head's height on top of #64 into the fork database, each a slot later than
  /// the one before, the first a slot after the head's; they are returned in that order.
  std::vector< std::shared_ptr<full_block_type> > set_up_irreversible_head( clean_database_fixture& fixture,
    const fc::ecc::private_key& key, uint32_t sibling_count = 0 )
  {
    database& db = *fixture.db;
    fixture.generate_blocks( 63 );
    BOOST_REQUIRE_EQUAL( db.head_block_num(), 65u );
    BOOST_REQUIRE_LT( db.get_last_irreversible_block_num(), 64u );

    const block_id_type block_64_id = fixture.get_block_reader().get_block_by_number( 64 )->get_block_id();
    std::vector< std::shared_ptr<full_block_type> > siblings;
    for( uint32_t i = 0; i < sibling_count; ++i )
    {
      siblings.push_back( scheduled_block_on( db, block_64_id, db.head_block_time() + HIVE_BLOCK_INTERVAL * ( i + 1 ), key ) );
      BOOST_REQUIRE( !PUSH_BLOCK( fixture.get_chain_plugin(), siblings.back() ) );
    }

    approve_block( fixture, db, fixture.get_block_reader().get_block_by_number( 65 ), key );
    BOOST_REQUIRE_EQUAL( db.get_last_irreversible_block_num(), 65u );
    for( const auto& sibling : siblings )
      BOOST_REQUIRE( fixture.get_block_reader().is_known_block( sibling->get_block_id() ) );
    return siblings;
  }
}

/// A switch whose first new block fails, starting from the last irreversible block itself, goes back to the
/// original chain: the head, its state and the fork database head are those from before the switch. The failed
/// block is not the one that completed the branch, so that one is refused, without an exception.
BOOST_AUTO_TEST_CASE( failed_fork_switch_from_last_irreversible_block_restores_original_chain )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    set_up_irreversible_head( fixture1, init_account_priv_key );

    fixture1.account_create( "alice", init_account_priv_key.get_public_key() );
    fixture1.generate_block();
    BOOST_REQUIRE_EQUAL( db1.head_block_num(), 66u );
    BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
    BOOST_REQUIRE( db1.find_account( "alice" ) != nullptr );
    const chain_position before( db1, fixture1.get_block_reader() );

    // the first one fails when it is applied
    const fc::time_point_sec head_time = db1.head_block_time();
    const auto bad_block = failing_block_on( db1, fixture1.get_block_reader().get_block_by_number( 65 )->get_block_id(),
                                             head_time, init_account_priv_key );
    const auto branch_tip = scheduled_block_on( db1, bad_block->get_block_id(), head_time + HIVE_BLOCK_INTERVAL,
                                                init_account_priv_key );
    BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    {
      existing_block_flow_control block_ctrl( branch_tip );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.refused() );
    }

    before.check_same( db1, fixture1.get_block_reader() );
    BOOST_CHECK( db1.find_account( "alice" ) != nullptr );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( branch_tip->get_block_id() ) );
    fixture1.validate_database();

    fixture1.generate_block();
    BOOST_CHECK_EQUAL( db1.head_block_num(), 67u );
  }
  FC_LOG_AND_RETHROW()
}

/// The same for a switch started by approvals of a block of another branch of equal length.
BOOST_AUTO_TEST_CASE( failed_approved_fork_switch_from_last_irreversible_block_restores_original_chain )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    set_up_irreversible_head( fixture1, init_account_priv_key );

    fixture1.account_create( "alice", init_account_priv_key.get_public_key() );
    fixture1.generate_block();
    BOOST_REQUIRE_EQUAL( db1.head_block_num(), 66u );
    BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
    const chain_position before( db1, fixture1.get_block_reader() );

    const auto bad_block = failing_block_on( db1, fixture1.get_block_reader().get_block_by_number( 65 )->get_block_id(),
                                             db1.head_block_time(), init_account_priv_key );
    BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    BOOST_CHECK_NO_THROW( approve_block( fixture1, db1, bad_block, init_account_priv_key ) );

    before.check_same( db1, fixture1.get_block_reader() );
    BOOST_CHECK( db1.find_account( "alice" ) != nullptr );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A longer branch that leaves the chain below the last irreversible block is not switched to: nothing is popped,
/// the branch is removed from the fork database and the block that completed it is reported as refused, not as
/// an error.
BOOST_AUTO_TEST_CASE( fork_switch_below_last_irreversible_block_is_refused )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    const auto siblings = set_up_irreversible_head( fixture1, init_account_priv_key, 2 );
    const chain_position before( db1, fixture1.get_block_reader() );

    for( const auto& sibling : siblings )
    {
      const auto branch_tip = scheduled_block_on( db1, sibling->get_block_id(),
                                                  sibling->get_block_header().timestamp + HIVE_BLOCK_INTERVAL, init_account_priv_key );
      existing_block_flow_control block_ctrl( branch_tip );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl, 0 ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.ignored() );
      BOOST_CHECK( block_ctrl.refused() );
      BOOST_CHECK( !block_ctrl.forked() );

      before.check_same( db1, fixture1.get_block_reader() );
      BOOST_CHECK( !fixture1.get_block_reader().is_known_block( sibling->get_block_id() ) );
      BOOST_CHECK( !fixture1.get_block_reader().is_known_block( branch_tip->get_block_id() ) );
    }
    fixture1.validate_database();

    fixture1.generate_block();
    BOOST_CHECK_EQUAL( db1.head_block_num(), 66u );
  }
  FC_LOG_AND_RETHROW()
}

/// The same for a switch started by approvals: the approvals are accepted, the node stays where it was.
BOOST_AUTO_TEST_CASE( approved_fork_switch_below_last_irreversible_block_is_refused )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    const auto siblings = set_up_irreversible_head( fixture1, init_account_priv_key, 2 );

    // a witness's approval counts only if it is for a higher block than the one before, so each attempt is a
    // block higher
    for( const auto& sibling : siblings )
    {
      fixture1.generate_block();
      BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
      const chain_position before( db1, fixture1.get_block_reader() );

      // as long as the head, so it would be stored without a switch; it leaves the chain below the last
      // irreversible block, so none of it is stored
      std::vector< std::shared_ptr<full_block_type> > branch{ sibling };
      while( branch.back()->get_block_num() < db1.head_block_num() )
      {
        branch.push_back( scheduled_block_on( db1, branch.back()->get_block_id(),
                                              branch.back()->get_block_header().timestamp + HIVE_BLOCK_INTERVAL, init_account_priv_key ) );
        BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, branch.back() ) );
      }

      BOOST_CHECK_NO_THROW( approve_block( fixture1, db1, branch.back(), init_account_priv_key ) );

      before.check_same( db1, fixture1.get_block_reader() );
      for( const auto& block : branch )
        BOOST_CHECK( !fixture1.get_block_reader().is_known_block( block->get_block_id() ) );
    }
    fixture1.validate_database();

    fixture1.generate_block();
    BOOST_CHECK_EQUAL( db1.head_block_num(), 68u );
  }
  FC_LOG_AND_RETHROW()
}

/// A switch that fails after one of the new blocks became irreversible stays on the new branch, even though it
/// is shorter than the original one. The failed block is above the pushed block, which stays applied: the push
/// succeeds, without an exception.
BOOST_AUTO_TEST_CASE( failed_fork_switch_keeps_block_made_irreversible_during_switch )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    fixture1.generate_blocks( 63 );
    BOOST_REQUIRE_EQUAL( db1.head_block_num(), 65u );

    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    for( uint32_t block_num = 1; block_num <= db1.head_block_num(); ++block_num )
    {
      PUSH_BLOCK( chain_plugin2, fixture1.get_block_reader().get_block_by_number( block_num ) );
      // the fixture applies the hardforks to db1 after block 1, do the same thing to db2 here
      if( block_num == 1 )
        db2.set_hardfork( 26 );
    }
    BOOST_REQUIRE_EQUAL( db1.head_block_id(), db2.head_block_id() );
    const auto block_65 = fixture1.get_block_reader().get_block_by_number( 65 );
    approve_block( fixture1, db1, block_65, init_account_priv_key );
    approve_block( fixture2, db2, block_65, init_account_priv_key );
    BOOST_REQUIRE_EQUAL( db2.get_last_irreversible_block_num(), 65u );

    // db2's own branch: two blocks, the first one a slot later than db1's block at that height, so they differ
    witness::block_producer block_producer2( chain_plugin2 );
    for( uint32_t slot : { 2, 1 } )
      GENERATE_BLOCK( block_producer2, db2.get_slot_time( slot ), db2.get_scheduled_witness( slot ),
                      init_account_priv_key, database::skip_nothing );
    BOOST_REQUIRE_EQUAL( db2.head_block_num(), 67u );
    BOOST_REQUIRE_EQUAL( db2.get_last_irreversible_block_num(), 65u );
    const block_id_type db2_original_head = db2.head_block_id();

    // db1's branch: a valid block, approved by the witnesses before db2 has it, then a bad block and one more
    fixture1.generate_block();
    const auto good_block = fixture1.get_block_reader().get_block_by_number( 66 );
    BOOST_REQUIRE_NE( good_block->get_block_id(), fixture2.get_block_reader().get_block_by_number( 66 )->get_block_id() );
    const auto bad_block = failing_block_on( db1, good_block->get_block_id(), db1.head_block_time() + HIVE_BLOCK_INTERVAL,
                                             init_account_priv_key );
    const auto branch_tip = scheduled_block_on( db1, bad_block->get_block_id(), db1.head_block_time() + 2 * HIVE_BLOCK_INTERVAL,
                                                init_account_priv_key );
    approve_block( fixture2, db2, good_block, init_account_priv_key );
    BOOST_REQUIRE_EQUAL( db2.head_block_id(), db2_original_head );

    // the last block arrives first, so the branch links, and the switch starts, only when its first block arrives
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin2, branch_tip ), unlinkable_block_exception );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin2, bad_block ), unlinkable_block_exception );
    BOOST_REQUIRE( chain_plugin2.is_unchecked_block( bad_block->get_block_id() ) );
    {
      existing_block_flow_control block_ctrl( good_block );
      bool switched = false;
      BOOST_CHECK_NO_THROW( switched = chain_plugin2.push_block( block_ctrl ) );
      BOOST_CHECK( switched );
      BOOST_CHECK( !block_ctrl.refused() );
    }

    BOOST_CHECK_EQUAL( db2.head_block_id(), good_block->get_block_id() );
    BOOST_CHECK_EQUAL( db2.get_last_irreversible_block_num(), 66u );
    BOOST_CHECK_EQUAL( fixture2.get_block_reader().head_block_id(), good_block->get_block_id() );
    BOOST_CHECK( !fixture2.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    fixture2.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /// A copy of @p block, the same but for its producer signature
  std::shared_ptr<full_block_type> with_signature( const std::shared_ptr<full_block_type>& block, const signature_type& signature )
  {
    signed_block copy = block->get_block();
    copy.witness_signature = signature;
    return full_block_type::create_from_signed_block( copy );
  }

  /// A copy of @p block signed with a key no witness has
  std::shared_ptr<full_block_type> with_foreign_signature( const std::shared_ptr<full_block_type>& block )
  {
    return with_signature( block, fc::ecc::private_key::generate().sign_compact( fc::sha256::hash( std::string( "another block" ) ) ) );
  }

  /// An empty block on @p previous by @p witness at @p timestamp, signed with @p key
  std::shared_ptr<full_block_type> signed_block_on( const block_id_type& previous, const std::string& witness,
                                                    fc::time_point_sec timestamp, const fc::ecc::private_key& key )
  {
    block_header header;
    header.previous = previous;
    header.witness = witness;
    header.timestamp = timestamp;
    return full_block_type::create_from_block_header_and_transactions( header, {}, &key );
  }

  /// A block control that records whether the pending transactions were applied again after its block
  template< typename BASE >
  class recording_block_flow_control final : public BASE
  {
  public:
    using BASE::BASE;

    virtual void on_end_of_processing( uint32_t _exp_txs, uint32_t _fail_txs, uint32_t _ok_txs, uint32_t _post_txs,
                                       uint32_t _drop_txs, size_t _mempool_size, uint32_t _lib ) const override
    {
      pending_reapplied = true;
      BASE::on_end_of_processing( _exp_txs, _fail_txs, _ok_txs, _post_txs, _drop_txs, _mempool_size, _lib );
    }

    mutable bool pending_reapplied = false;
  };
  using recording_p2p_block_flow_control = recording_block_flow_control< p2p_block_flow_control >;

  /// Counts the blocks whose push the database announced as finished (what the witness plugin fast-confirms)
  class finished_pushes
  {
  public:
    finished_pushes( database& db, hive::plugins::chain::chain_plugin& chain )
    {
      _connection = db.add_finish_push_block_handler( [this]( const block_notification& ) { ++count; }, chain, 0 );
    }
    ~finished_pushes() { hive::utilities::disconnect_signal( _connection ); }

    uint32_t count = 0;

  private:
    database::signal_connection_ptr _connection;
  };

  /// Makes a plugin fail, with a plugin_exception, as the block @p failing_id is applied, while it exists
  class failing_plugin
  {
  public:
    failing_plugin( database& db, hive::plugins::chain::chain_plugin& chain, const block_id_type& failing_id )
    {
      _connection = db.add_pre_apply_block_handler( [failing_id]( const block_notification& note )
      {
        HIVE_ASSERT( note.block_id != failing_id, plugin_exception, "Plugin failed on block ${id}", ( "id", failing_id ) );
      }, chain, 0 );
    }
    ~failing_plugin() { hive::utilities::disconnect_signal( _connection ); }

  private:
    database::signal_connection_ptr _connection;
  };

  /// Pushes to @p chain the blocks of @p from up to block @p last
  void copy_chain( hived_fixture& from, hive::plugins::chain::chain_plugin& chain, database& db, uint32_t last )
  {
    for( uint32_t block_num = db.head_block_num() + 1; block_num <= last; ++block_num )
    {
      PUSH_BLOCK( chain, from.get_block_reader().get_block_by_number( block_num ) );
      // the fixture applies the hardforks after block 1, the copy gets them there too
      if( block_num == 1 )
        db.set_hardfork( from.db->get_hardfork_property_object().last_hardfork );
    }
    BOOST_REQUIRE_EQUAL( db.head_block_num(), last );
  }

  /// The blocks a chain plugin released after their producer signature was checked
  struct released_blocks
  {
    released_blocks( hive::plugins::chain::chain_plugin& chain ) : _chain( chain )
    {
      _chain.set_block_release_callback( [this]( const std::shared_ptr<full_block_type>& block ) { ids.push_back( block->get_block_id() ); } );
    }
    ~released_blocks() { _chain.set_block_release_callback( {} ); }

    std::vector< block_id_type > ids;

  private:
    hive::plugins::chain::chain_plugin& _chain;
  };
}

/// A block from p2p on the head whose producer signature doesn't match the key the witness it names has (signed with
/// another key, by a name no witness has, or not at all) is refused without an exception: not stored, no
/// notification of a finished push, the pending transactions not applied again. In sync mode such a block fails as
/// any invalid block. The genuine block of that height then applies. Without the signature check
/// (skip_witness_signature) nothing is refused.
BOOST_AUTO_TEST_CASE( block_on_head_with_mismatched_signature_is_refused )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 7 );
    const uint32_t genuine_num = db1.head_block_num() - 1;
    const auto genuine = fixture1.get_block_reader().get_block_by_number( genuine_num );
    const auto next = fixture1.get_block_reader().get_block_by_number( genuine_num + 1 );

    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, genuine_num - 1 );
    const chain_position before( db2, fixture2.get_block_reader() );
    // a pending transaction, which a push that changes the state takes out and applies again
    fixture2.account_create( "alice", fixture2.init_account_pub_key );
    finished_pushes finished( db2, chain_plugin2 );

    signed_block unknown_producer = genuine->get_block();
    unknown_producer.witness = "nobody";
    const std::vector< std::shared_ptr<full_block_type> > mismatched = {
      with_foreign_signature( genuine ),
      full_block_type::create_from_block_header_and_transactions( unknown_producer, {}, &fixture2.init_account_priv_key ),
      with_signature( genuine, signature_type() ) };
    for( const auto& block : mismatched )
    {
      BOOST_REQUIRE( block->get_block_id() != genuine->get_block_id() );
      recording_p2p_block_flow_control block_ctrl( block, database::skip_nothing );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin2.push_block( block_ctrl ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.refused() );
      BOOST_CHECK( !block_ctrl.kept_unchecked() );
      BOOST_CHECK( !block_ctrl.pending_reapplied );
      BOOST_CHECK( !fixture2.get_block_reader().is_known_block( block->get_block_id() ) );
      before.check_same( db2, fixture2.get_block_reader() );
    }
    BOOST_CHECK_EQUAL( finished.count, 0u );

    {
      recording_block_flow_control< sync_block_flow_control > block_ctrl( mismatched.front(), database::skip_nothing );
      BOOST_CHECK_THROW( chain_plugin2.push_block( block_ctrl ), fc::exception );
      BOOST_CHECK( !block_ctrl.refused() );
      BOOST_CHECK( !fixture2.get_block_reader().is_known_block( mismatched.front()->get_block_id() ) );
      before.check_same( db2, fixture2.get_block_reader() );
    }

    {
      recording_p2p_block_flow_control block_ctrl( genuine, database::skip_nothing );
      BOOST_CHECK_NO_THROW( chain_plugin2.push_block( block_ctrl ) );
      BOOST_CHECK( !block_ctrl.refused() );
      BOOST_CHECK( block_ctrl.pending_reapplied );
      BOOST_CHECK( db2.head_block_id() == genuine->get_block_id() );
      BOOST_CHECK_EQUAL( finished.count, 1u );
    }

    {
      const auto foreign_next = with_foreign_signature( next );
      p2p_block_flow_control block_ctrl( foreign_next, database::skip_nothing );
      BOOST_CHECK_NO_THROW( chain_plugin2.push_block( block_ctrl, database::skip_witness_signature ) );
      BOOST_CHECK( !block_ctrl.refused() );
      BOOST_CHECK( db2.head_block_id() == foreign_next->get_block_id() );
    }
  }
  FC_LOG_AND_RETHROW()
}

/// A block that didn't link when it came, linked by the block pushed after it, is checked against the state once
/// its parent is applied: one whose producer signature doesn't match is removed with the blocks built on it, without
/// an exception, and the pushed block applies as any other.
BOOST_AUTO_TEST_CASE( linked_block_with_mismatched_signature_is_removed )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 7 );
    const uint32_t common_num = db1.head_block_num() - 2;
    const auto parent = fixture1.get_block_reader().get_block_by_number( common_num + 1 );
    const auto genuine_child = fixture1.get_block_reader().get_block_by_number( common_num + 2 );

    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, common_num );

    const auto bad_child = with_foreign_signature( genuine_child );
    const auto grandchild = signed_block_on( bad_child->get_block_id(), genuine_child->get_block_header().witness,
      genuine_child->get_block_header().timestamp + HIVE_BLOCK_INTERVAL, fixture2.init_account_priv_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin2, grandchild ), unlinkable_block_exception );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin2, bad_child ), unlinkable_block_exception );
    BOOST_REQUIRE( fixture2.get_block_reader().is_known_block( bad_child->get_block_id() ) );

    recording_p2p_block_flow_control block_ctrl( parent, database::skip_nothing );
    BOOST_CHECK_NO_THROW( chain_plugin2.push_block( block_ctrl ) );
    BOOST_CHECK( !block_ctrl.refused() );
    BOOST_CHECK( !block_ctrl.ignored() );
    BOOST_CHECK( db2.head_block_id() == parent->get_block_id() );
    BOOST_CHECK( fixture2.get_block_reader().head_block_id() == parent->get_block_id() );
    BOOST_CHECK( !fixture2.get_block_reader().is_known_block( bad_child->get_block_id() ) );
    BOOST_CHECK( !fixture2.get_block_reader().is_known_block( grandchild->get_block_id() ) );
    fixture2.validate_database();

    PUSH_BLOCK( chain_plugin2, genuine_child );
    BOOST_CHECK( db2.head_block_id() == genuine_child->get_block_id() );
  }
  FC_LOG_AND_RETHROW()
}

/// A switch that fails at its first block removes that block with every block built on it, of the branch switched to
/// or of another: two blocks at the next height built on it, stored before it, are removed both. A block that comes
/// later on one of them is refused without an exception and not stored, and the head stays.
BOOST_AUTO_TEST_CASE( failed_fork_switch_removes_every_block_built_on_failed_block )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    fixture1.generate_blocks( 63 );
    const auto head = fixture1.get_block_reader().head_block();
    const block_id_type head_id = head->get_block_id();
    const fc::time_point_sec head_time = head->get_block_header().timestamp;
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), head->get_block_num() - 1 );

    const auto failing = failing_block_on( db1, head->get_block_header().previous, head_time, fixture1.init_account_priv_key );
    const auto child = scheduled_block_on( db1, failing->get_block_id(), head_time + HIVE_BLOCK_INTERVAL,
                                           fixture1.init_account_priv_key );
    const auto sibling = scheduled_block_on( db1, failing->get_block_id(), head_time + 2 * HIVE_BLOCK_INTERVAL,
                                             fixture1.init_account_priv_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, child ), unlinkable_block_exception );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, sibling ), unlinkable_block_exception );
    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin1, failing ), fc::exception );
    BOOST_CHECK( db1.head_block_id() == head_id );
    BOOST_CHECK( fixture1.get_block_reader().head_block_id() == head_id );

    const auto later = scheduled_block_on( db1, sibling->get_block_id(), head_time + 3 * HIVE_BLOCK_INTERVAL,
                                           fixture1.init_account_priv_key );
    existing_block_flow_control block_ctrl( later );
    bool switched = true;
    BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl ) );
    BOOST_CHECK( !switched );
    BOOST_CHECK( block_ctrl.refused() );
    BOOST_CHECK( db1.head_block_id() == head_id );
    BOOST_CHECK( fixture1.get_block_reader().head_block_id() == head_id );
    for( const auto& block : { failing, child, sibling, later } )
      BOOST_CHECK( !fixture1.get_block_reader().is_known_block( block->get_block_id() ) );
    fixture1.validate_database();

    fixture1.generate_block();
    BOOST_CHECK( db1.head_block_num() == head->get_block_num() + 1 );
  }
  FC_LOG_AND_RETHROW()
}

/// A block on another branch counts and is relayed as before when its producer fits the branch: the witness scheduled
/// for its slot, signed with that witness's key. One that can't be valid on the branch (a witness out of the schedule
/// with its own key, a name no witness has) is refused for its producer: not stored, without an exception, a
/// notification of a finished push or the pending transactions applied again. One of the scheduled witness signed with
/// another key is kept unchecked, without any of those either. A block whose parent is not stored is kept unchecked, at
/// most MAX_UNCHECKED_BLOCKS_PER_HEIGHT of them at one height: one more takes the place of the oldest one, which
/// nothing builds on, without an exception.
BOOST_AUTO_TEST_CASE( fork_blocks_refused_unless_their_producer_fits )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const fc::ecc::private_key alice_key = fixture1.generate_private_key( "alice" );
    fixture1.generate_blocks( 63 );
    fixture1.account_create( "alice", alice_key.get_public_key() );
    fixture1.witness_create( "alice", alice_key, "url", alice_key.get_public_key(), HIVE_MIN_PRODUCER_REWARD );
    fixture1.generate_block();
    fixture1.generate_block();
    BOOST_REQUIRE( db1.find_witness( "alice" ) != nullptr );

    const auto head = fixture1.get_block_reader().head_block();
    const block_id_type fork_parent = head->get_block_header().previous;
    const fc::time_point_sec fork_time = head->get_block_header().timestamp;
    const witness_schedule_object& wso = db1.get_witness_schedule_object();
    const std::string scheduled = witness_scheduled_at( db1, fork_time );
    for( const witness_schedule_object* schedule : { &wso, &db1.get_future_witness_schedule_object() } )
      for( uint32_t i = 0; i < schedule->num_scheduled_witnesses; ++i )
        BOOST_REQUIRE( schedule->current_shuffled_witnesses[ i ] != "alice" );

    // a pending transaction, which a push that changes the state takes out and applies again
    fixture1.account_create( "bob", fixture1.init_account_pub_key );
    finished_pushes finished( db1, chain_plugin1 );

    const auto checked = signed_block_on( fork_parent, scheduled, fork_time, fixture1.init_account_priv_key );
    {
      existing_block_flow_control block_ctrl( checked );
      BOOST_CHECK( !chain_plugin1.push_block( block_ctrl ) );
      BOOST_CHECK( block_ctrl.ignored() );
      BOOST_CHECK( !block_ctrl.kept_unchecked() );
      BOOST_CHECK( fixture1.get_block_reader().is_known_block( checked->get_block_id() ) );
      BOOST_CHECK( !chain_plugin1.is_unchecked_block( checked->get_block_id() ) );
    }
    BOOST_CHECK_EQUAL( finished.count, 1u );

    {
      const fc::time_point_sec next_time = fork_time + HIVE_BLOCK_INTERVAL;
      const auto with_other_key = signed_block_on( fork_parent, witness_scheduled_at( db1, next_time ), next_time, alice_key );
      recording_block_flow_control< existing_block_flow_control > block_ctrl( with_other_key );
      BOOST_CHECK_NO_THROW( BOOST_CHECK( !chain_plugin1.push_block( block_ctrl ) ) );
      BOOST_CHECK( block_ctrl.kept_unchecked() );
      BOOST_CHECK( !block_ctrl.refused() );
      BOOST_CHECK( !block_ctrl.pending_reapplied );
      BOOST_CHECK( chain_plugin1.is_unchecked_block( with_other_key->get_block_id() ) );
    }
    const std::vector< std::shared_ptr<full_block_type> > refused = {
      signed_block_on( fork_parent, "alice", fork_time, alice_key ),
      signed_block_on( fork_parent, "nobody", fork_time, fixture1.init_account_priv_key ) };
    for( const auto& block : refused )
    {
      recording_block_flow_control< existing_block_flow_control > block_ctrl( block );
      BOOST_CHECK_NO_THROW( BOOST_CHECK( !chain_plugin1.push_block( block_ctrl ) ) );
      BOOST_CHECK( block_ctrl.producer_refused() );
      BOOST_CHECK( block_ctrl.refused() );
      BOOST_CHECK( !block_ctrl.kept_unchecked() );
      BOOST_CHECK( !block_ctrl.pending_reapplied );
      BOOST_CHECK( !fixture1.get_block_reader().is_known_block( block->get_block_id() ) );
    }
    BOOST_CHECK_EQUAL( finished.count, 1u );
    BOOST_CHECK( db1.head_block_id() == head->get_block_id() );

    // more of them at that height are refused as well; as many on a parent that isn't stored are kept unchecked, and
    // the last ones stay
    const block_id_type missing_parent = signed_block_on( head->get_block_id(), scheduled, fork_time + HIVE_BLOCK_INTERVAL,
                                                          alice_key )->get_block_id();
    for( const block_id_type& parent : { fork_parent, missing_parent } )
    {
      std::vector< std::shared_ptr<full_block_type> > stored;
      for( uint32_t i = 0; i < 100; ++i )
      {
        const auto copy = signed_block_on( parent, "nobody", fork_time + i, alice_key );
        recording_block_flow_control< existing_block_flow_control > block_ctrl( copy );
        try
        {
          chain_plugin1.push_block( block_ctrl );
        }
        catch( const unlinkable_block_exception& )
        {
          BOOST_CHECK( parent == missing_parent );
        }
        BOOST_CHECK( !block_ctrl.pending_reapplied );
        if( parent == fork_parent )
        {
          BOOST_CHECK( block_ctrl.producer_refused() );
          BOOST_CHECK( !fixture1.get_block_reader().is_known_block( copy->get_block_id() ) );
          continue;
        }
        BOOST_CHECK( chain_plugin1.is_unchecked_block( copy->get_block_id() ) );
        stored.push_back( copy );
      }
      for( size_t i = 0; i < stored.size(); ++i )
        BOOST_CHECK_EQUAL( fixture1.get_block_reader().is_known_block( stored[ i ]->get_block_id() ),
                           i + fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT >= stored.size() );
    }
    BOOST_CHECK_EQUAL( finished.count, 1u );
    BOOST_CHECK( db1.head_block_id() == head->get_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// Unchecked blocks are no votes: a branch of six blocks on top of a block, naming six witnesses of the schedule, that
/// came before their parent and linked as blocks of another branch with no state head to check them against (kept
/// unchecked then), doesn't make the block irreversible, while the same branch stored in order, each block on the
/// state head, does.
BOOST_FIXTURE_TEST_CASE( unchecked_blocks_are_no_votes, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const witness_schedule_object& wso = db->get_witness_schedule_object();
    BOOST_REQUIRE_GE( wso.num_scheduled_witnesses, 8u );
    std::vector< const witness_object* > scheduled_witnesses;
    for( uint32_t i = 0; i < 8; ++i )
      scheduled_witnesses.push_back( &db->get_witness( wso.current_shuffled_witnesses[ i ] ) );
    const unsigned witnesses_required = 8;
    // two of the eight approve the block, the branch on it would make it eight
    const auto root = signed_block_on( block_id_type(), HIVE_INIT_MINER_NAME, fc::time_point_sec( 3 ), init_account_priv_key );
    const auto voted = signed_block_on( root->get_block_id(), "nobody", fc::time_point_sec( 6 ), init_account_priv_key );
    const std::map< account_name_type, block_id_type > fast_confirmations = {
      { scheduled_witnesses[ 6 ]->owner, voted->get_block_id() }, { scheduled_witnesses[ 7 ]->owner, voted->get_block_id() } };

    auto block_storage = block_storage_i::create_storage( LEGACY_SINGLE_FILE_BLOCK_LOG, theApp, *thread_pool );
    for( const bool in_order : { false, true } )
    {
      sync_block_writer writer( *block_storage, *db, theApp );
      std::vector< std::shared_ptr< full_block_type > > branch;
      for( uint32_t i = 0; i < 6; ++i )
        branch.push_back( signed_block_on( i == 0 ? voted->get_block_id() : branch.back()->get_block_id(),
                                           scheduled_witnesses[ i ]->owner, fc::time_point_sec( 9 + 3 * i ), init_account_priv_key ) );
      // a state head above every block keeps them all in the fork database without applying any; one in order is taken
      // as built on the state head, so it is not checked as a block of another branch
      const auto push = [&]( const std::shared_ptr< full_block_type >& block, uint32_t skip )
      {
        existing_block_flow_control block_ctrl( block );
        const block_id_type state_head = in_order ? block->get_block_header().previous : block_id_type();
        writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), state_head, skip, nullptr, nullptr );
        BOOST_REQUIRE( block_ctrl.ignored() );
      };
      push( root, database::skip_merkle_check | database::skip_witness_signature );
      if( !in_order )
        for( const auto& block : branch )
          BOOST_CHECK_THROW( push( block, database::skip_merkle_check ), unlinkable_block_exception );
      push( voted, database::skip_merkle_check | database::skip_witness_signature );
      if( in_order )
        for( const auto& block : branch )
          push( block, database::skip_merkle_check | database::skip_witness_signature );
      for( const auto& block : branch )
        BOOST_CHECK_EQUAL( writer.is_unchecked_block( block->get_block_id() ), !in_order );

      const auto result = writer.find_new_last_irreversible_block( scheduled_witnesses, fast_confirmations, witnesses_required, 1 );
      if( in_order )
      {
        BOOST_REQUIRE( result );
        BOOST_CHECK_EQUAL( result->new_last_irreversible_block_num, 2u );
      }
      else
        BOOST_CHECK( !result );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// A switch to a branch whose lower blocks are no longer in the fork database (it leaves the chain two or three
/// blocks below the last irreversible block) is refused as one below the last irreversible block: no exception, the
/// head, its state and the fork database head stay, what is left of the branch is removed, and the block that
/// completed it is reported as refused. The same for a switch started by approvals. The next block applies.
BOOST_AUTO_TEST_CASE( fork_switch_to_branch_with_removed_blocks_is_refused )
{
  try
  {
    for( const uint32_t depth : { 2u, 3u } )
      for( const bool by_approval : { false, true } )
        BOOST_TEST_CONTEXT( "depth " << depth << ( by_approval ? ", by approval" : ", by a block" ) )
        {
          SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
          hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
          const auto init_account_priv_key = fixture1.init_account_priv_key;
          fixture1.generate_blocks( 63 );
          BOOST_REQUIRE_EQUAL( db1.head_block_num(), 65u );
          BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), 65u - depth );

          // a branch up to the head's height, from the block @p depth below the block made irreversible next, a slot
          // later than the chain; up to its first reshuffle in the schedule of the block it leaves the chain at
          const uint32_t fork_point = 65 - depth;
          const uint32_t first_reshuffle = ( fork_point / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
          std::vector< std::shared_ptr<full_block_type> > branch{ fixture1.get_block_reader().get_block_by_number( fork_point ) };
          while( branch.back()->get_block_num() < 65 )
          {
            const fc::time_point_sec timestamp = branch.back()->get_block_header().timestamp +
                                                 ( branch.size() == 1 ? 2 : 1 ) * HIVE_BLOCK_INTERVAL;
            const uint32_t schedule_block_num = branch.back()->get_block_num() + 1 <= first_reshuffle ? fork_point : db1.head_block_num();
            branch.push_back( block_by( branch.back()->get_block_id(), witness_scheduled_at( db1, timestamp, schedule_block_num ),
                                        timestamp, init_account_priv_key ) );
            BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, branch.back() ) );
            BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( branch.back()->get_block_id() ) );
          }
          branch.erase( branch.begin() );
          approve_block( fixture1, db1, fixture1.get_block_reader().get_block_by_number( 65 ), init_account_priv_key );
          BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
          // the fork database starts at the last irreversible block now
          BOOST_REQUIRE( !fixture1.get_block_reader().is_known_block( branch.front()->get_block_id() ) );
          BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( branch.back()->get_block_id() ) );

          // the next block of the branch
          const fc::time_point_sec next_time = branch.back()->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
          const auto next_block = block_by( branch.back()->get_block_id(), witness_scheduled_at( db1, next_time ), next_time,
                                            init_account_priv_key );
          if( by_approval )
          {
            fixture1.generate_block();
            branch.push_back( next_block );
            // it can't be switched to, so it is not stored
            BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, branch.back() ) );
            const chain_position before( db1, fixture1.get_block_reader() );
            BOOST_CHECK_NO_THROW( approve_block( fixture1, db1, branch.back(), init_account_priv_key ) );
            before.check_same( db1, fixture1.get_block_reader() );
          }
          else
          {
            const chain_position before( db1, fixture1.get_block_reader() );
            branch.push_back( next_block );
            existing_block_flow_control block_ctrl( branch.back() );
            bool switched = true;
            BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl ) );
            BOOST_CHECK( !switched );
            BOOST_CHECK( block_ctrl.refused() );
            BOOST_CHECK( !block_ctrl.forked() );
            before.check_same( db1, fixture1.get_block_reader() );
          }
          for( const auto& block : branch )
            BOOST_CHECK( !fixture1.get_block_reader().is_known_block( block->get_block_id() ) );
          fixture1.validate_database();

          const uint32_t head = db1.head_block_num();
          fixture1.generate_block();
          BOOST_CHECK_EQUAL( db1.head_block_num(), head + 1 );
        }
  }
  FC_LOG_AND_RETHROW()
}

/// Two branches, a witness changing its signing key on one only and producing a block with the new key there: a
/// node on either branch stores the other one's block of that witness as checked (on the branch without the change,
/// the block signed with the key set on the other branch; on the one with it, the block signed with the key the
/// witness had where the branches part, which its state no longer has), as the other blocks. None is kept unchecked,
/// so none is handed over to be relayed later (each is relayed by whoever pushed it). When the other branch gets
/// longer, the node switches to it, and ends on the longer branch. When the switch fails, at a block above the
/// pushed one, and the node goes back to its branch, the switch is refused without an exception; when the branch gets
/// longer, the switch to it succeeds.
BOOST_AUTO_TEST_CASE( fork_blocks_checked_against_key_at_fork_point_or_set_on_branch )
{
  try
  {
    enum class outcome { branch_with_change_wins, branch_without_change_wins, switch_fails };
    for( const outcome expected : { outcome::branch_with_change_wins, outcome::branch_without_change_wins, outcome::switch_fails } )
      BOOST_TEST_CONTEXT( "outcome " << static_cast< int >( expected ) )
      {
        SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
        auto common_logging_config = fixture1.get_logging_config();
        hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
        const auto init_key = fixture1.init_account_priv_key;
        fixture1.generate_blocks( 63 );
        fc::temp_directory dir2( hive::utilities::temp_directory_path() );
        SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
        copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
        released_blocks released1( chain_plugin1 );
        released_blocks released2( chain_plugin2 );

        // the witness of the third slot from now changes its key on db2's branch, in the block of the second slot
        const account_name_type changing = db2.get_scheduled_witness( 3 );
        BOOST_REQUIRE( changing != db2.get_scheduled_witness( 2 ) );
        const fc::ecc::private_key new_key = fixture2.generate_private_key( "new signing key" );
        witness_update_operation key_change;
        key_change.owner = changing;
        key_change.url = "url";
        key_change.block_signing_key = new_key.get_public_key();
        key_change.fee = asset( 0, HIVE_SYMBOL );
        fixture2.push_transaction( key_change, init_key );

        const uint32_t without_change_length = expected == outcome::branch_without_change_wins ? 4 : 3;
        const uint32_t with_change_length = expected == outcome::branch_with_change_wins ? 4 : expected == outcome::switch_fails ? 2 : 3;
        // db1's branch: a block every slot, the third by the changing witness with its old key
        std::vector< std::shared_ptr<full_block_type> > without_change;
        for( uint32_t i = 0; i < without_change_length; ++i )
        {
          fixture1.generate_block();
          without_change.push_back( fixture1.get_block_reader().head_block() );
        }
        BOOST_REQUIRE( without_change[ 2 ]->get_block_header().witness == changing );
        // db2's branch: the slot before the first missed, then the changing witness with its new key
        witness::block_producer block_producer2( chain_plugin2 );
        std::vector< std::shared_ptr<full_block_type> > with_change;
        for( uint32_t i = 0; i < with_change_length; ++i )
        {
          const uint32_t slot = i == 0 ? 2 : 1;
          const account_name_type witness = db2.get_scheduled_witness( slot );
          with_change.push_back( GENERATE_BLOCK( block_producer2, db2.get_slot_time( slot ), witness,
                                                 witness == changing ? new_key : init_key, database::skip_nothing ) );
        }
        BOOST_REQUIRE( with_change[ 1 ]->get_block_header().witness == changing );
        BOOST_REQUIRE( db2.get_witness( changing ).signing_key == public_key_type( new_key.get_public_key() ) );

        const auto deliver = [&]( hive::plugins::chain::chain_plugin& chain, const std::vector< std::shared_ptr<full_block_type> >& blocks,
                                  const std::shared_ptr<full_block_type>& expected_checked )
        {
          for( const auto& block : blocks )
          {
            existing_block_flow_control block_ctrl( block );
            BOOST_CHECK_NO_THROW( chain.push_block( block_ctrl ) );
            if( block_ctrl.forked() )
              break;
            BOOST_CHECK( !block_ctrl.kept_unchecked() );
            BOOST_CHECK( !block_ctrl.refused() );
            BOOST_CHECK( !chain.is_unchecked_block( block->get_block_id() ) );
            if( block == expected_checked )
              BOOST_CHECK( chain.block_reader().is_known_block( block->get_block_id() ) );
          }
        };
        deliver( chain_plugin1, with_change, with_change[ 1 ] );

        if( expected == outcome::switch_fails )
        {
          // the first one fails when it is applied
          const fc::time_point_sec bad_time = with_change.back()->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
          BOOST_REQUIRE( witness_scheduled_at( db2, bad_time ) != changing );
          BOOST_REQUIRE( witness_scheduled_at( db2, bad_time + HIVE_BLOCK_INTERVAL ) != changing );
          const auto bad_block = failing_block_on( db2, with_change.back()->get_block_id(), bad_time, init_key );
          const auto branch_tip = scheduled_block_on( db2, bad_block->get_block_id(), bad_time + HIVE_BLOCK_INTERVAL, init_key );
          BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
          BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
          {
            existing_block_flow_control block_ctrl( branch_tip );
            bool switched = true;
            BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl ) );
            BOOST_CHECK( !switched );
            BOOST_CHECK( block_ctrl.refused() );
          }
          BOOST_CHECK( db1.head_block_id() == without_change.back()->get_block_id() );
          BOOST_CHECK( fixture1.get_block_reader().head_block_id() == without_change.back()->get_block_id() );
          BOOST_CHECK( !fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
          BOOST_CHECK( !fixture1.get_block_reader().is_known_block( branch_tip->get_block_id() ) );
          BOOST_CHECK( released1.ids.empty() );
          fixture1.validate_database();

          for( uint32_t i = 0; i < 2; ++i )
          {
            const account_name_type witness = db2.get_scheduled_witness( 1 );
            with_change.push_back( GENERATE_BLOCK( block_producer2, db2.get_slot_time( 1 ), witness,
                                                   witness == changing ? new_key : init_key, database::skip_nothing ) );
          }
          deliver( chain_plugin1, { with_change[ 2 ], with_change[ 3 ] }, nullptr );
          BOOST_CHECK( db1.head_block_id() == with_change.back()->get_block_id() );
          BOOST_CHECK( released1.ids.empty() );
        }
        else
        {
          deliver( chain_plugin2, without_change, without_change[ 2 ] );

          const bool changed_branch_longer = expected == outcome::branch_with_change_wins;
          hive::plugins::chain::chain_plugin& switched = changed_branch_longer ? chain_plugin1 : chain_plugin2;
          database& switched_db = changed_branch_longer ? db1 : db2;
          const auto& longer = changed_branch_longer ? with_change : without_change;
          const auto& changing_witness_block = changed_branch_longer ? with_change[ 1 ] : without_change[ 2 ];
          BOOST_CHECK( switched_db.head_block_id() == longer.back()->get_block_id() );
          BOOST_CHECK( !switched.is_unchecked_block( changing_witness_block->get_block_id() ) );
          BOOST_CHECK( released1.ids.empty() );
          BOOST_CHECK( released2.ids.empty() );
          database& other_db = changed_branch_longer ? db2 : db1;
          BOOST_CHECK( other_db.head_block_id() == longer.back()->get_block_id() );
        }
      }
  }
  FC_LOG_AND_RETHROW()
}

/// A pushed block signed with a key set on its branch links blocks stored before it and makes the node switch to their
/// branch. It applies, the block above it fails, and the node switches back, so the pushed block is refused. It stays
/// stored, and a later switch applies it again. No block is handed over to be relayed later: none was kept unchecked
/// once it linked.
BOOST_AUTO_TEST_CASE( pushed_block_of_reverted_fork_switch_applied_by_later_switch )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    released_blocks released1( chain_plugin1 );

    // the witness of the third slot from now changes its key on db2's branch, in the block of the second slot
    const account_name_type changing = db2.get_scheduled_witness( 3 );
    BOOST_REQUIRE( changing != db2.get_scheduled_witness( 2 ) );
    const fc::ecc::private_key new_key = fixture2.generate_private_key( "new signing key" );
    witness_update_operation key_change;
    key_change.owner = changing;
    key_change.url = "url";
    key_change.block_signing_key = new_key.get_public_key();
    key_change.fee = asset( 0, HIVE_SYMBOL );
    fixture2.push_transaction( key_change, init_key );

    fixture1.generate_blocks( 3 );
    const block_id_type original_head_id = db1.head_block_id();
    witness::block_producer block_producer2( chain_plugin2 );
    const auto produce2 = [&]( uint32_t slot )
    {
      const account_name_type witness = db2.get_scheduled_witness( slot );
      return GENERATE_BLOCK( block_producer2, db2.get_slot_time( slot ), witness, witness == changing ? new_key : init_key,
                             database::skip_nothing );
    };
    const auto first = produce2( 2 );
    const auto pushed = produce2( 1 );
    BOOST_REQUIRE( pushed->get_block_header().witness == changing );

    PUSH_BLOCK( chain_plugin1, first );
    // the first one fails when it is applied
    const fc::time_point_sec bad_time = pushed->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
    BOOST_REQUIRE( witness_scheduled_at( db2, bad_time ) != changing );
    BOOST_REQUIRE( witness_scheduled_at( db2, bad_time + HIVE_BLOCK_INTERVAL ) != changing );
    const auto bad_block = failing_block_on( db2, pushed->get_block_id(), bad_time, init_key );
    const auto branch_tip = scheduled_block_on( db2, bad_block->get_block_id(), bad_time + HIVE_BLOCK_INTERVAL, init_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, bad_block ), unlinkable_block_exception );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, branch_tip ), unlinkable_block_exception );
    {
      existing_block_flow_control block_ctrl( pushed );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin1.push_block( block_ctrl ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.refused() );
    }
    BOOST_CHECK( db1.head_block_id() == original_head_id );
    BOOST_CHECK( fixture1.get_block_reader().is_known_block( pushed->get_block_id() ) );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( bad_block->get_block_id() ) );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( branch_tip->get_block_id() ) );
    BOOST_CHECK( released1.ids.empty() );
    fixture1.validate_database();

    for( uint32_t i = 0; i < 2; ++i )
      PUSH_BLOCK( chain_plugin1, produce2( 1 ) );
    BOOST_CHECK( db1.head_block_id() == db2.head_block_id() );
    BOOST_CHECK( released1.ids.empty() );
  }
  FC_LOG_AND_RETHROW()
}

/// A block that fails to apply only on this node (a plugin fails) is removed, but not as one that can never be
/// applied: a block built on it is reported unlinkable as any block whose parent isn't stored, not refused, and once
/// the failed block is pushed again and applies, the block built on it links and applies too. A block built on a block
/// removed because it can never be applied is still refused.
BOOST_AUTO_TEST_CASE( block_built_on_block_failed_on_this_node_is_not_refused )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    fixture1.generate_blocks( 63 );
    const auto head = fixture1.get_block_reader().head_block();
    const uint32_t parent_num = head->get_block_num() - 1;
    const auto parent = fixture1.get_block_reader().get_block_by_number( parent_num );

    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, parent_num - 1 );
    {
      failing_plugin failing( db2, chain_plugin2, parent->get_block_id() );
      BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin2, parent ), plugin_exception );
    }
    BOOST_CHECK_EQUAL( db2.head_block_num(), parent_num - 1 );
    BOOST_CHECK( !fixture2.get_block_reader().is_known_block( parent->get_block_id() ) );
    {
      existing_block_flow_control block_ctrl( head );
      BOOST_CHECK_THROW( chain_plugin2.push_block( block_ctrl ), unlinkable_block_exception );
      BOOST_CHECK( !block_ctrl.refused() );
    }
    PUSH_BLOCK( chain_plugin2, parent );
    BOOST_CHECK( db2.head_block_id() == head->get_block_id() );
    fixture2.validate_database();

    const fc::time_point_sec head_time = head->get_block_header().timestamp;
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), parent_num );
    const auto failing = failing_block_on( db1, head->get_block_header().previous, head_time, fixture1.init_account_priv_key );
    const auto child = scheduled_block_on( db1, failing->get_block_id(), head_time + HIVE_BLOCK_INTERVAL,
                                           fixture1.init_account_priv_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, child ), unlinkable_block_exception );
    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin1, failing ), fc::exception );
    BOOST_CHECK( db1.head_block_id() == head->get_block_id() );
    const auto later = scheduled_block_on( db1, failing->get_block_id(), head_time + 2 * HIVE_BLOCK_INTERVAL,
                                           fixture1.init_account_priv_key );
    existing_block_flow_control block_ctrl( later );
    BOOST_CHECK_NO_THROW( chain_plugin1.push_block( block_ctrl ) );
    BOOST_CHECK( block_ctrl.refused() );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( later->get_block_id() ) );
  }
  FC_LOG_AND_RETHROW()
}

/// A witness changes its signing key on one branch only and produces a block with the new key there, which a node on
/// the other branch stores as checked, however many blocks at its height were refused before for their producer
/// (more than the bound of unchecked blocks at a height): the block built on it links to it, and the node switches to
/// that branch when it gets longer.
BOOST_AUTO_TEST_CASE( block_of_winning_branch_stored_after_refused_blocks_at_its_height )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    hive::plugins::chain::chain_plugin& chain_plugin1 = fixture1.get_chain_plugin();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );

    // the witness of the third slot from now changes its key on db2's branch, in the block of the second slot
    const account_name_type changing = db2.get_scheduled_witness( 3 );
    BOOST_REQUIRE( changing != db2.get_scheduled_witness( 2 ) );
    const fc::ecc::private_key new_key = fixture2.generate_private_key( "new signing key" );
    witness_update_operation key_change;
    key_change.owner = changing;
    key_change.url = "url";
    key_change.block_signing_key = new_key.get_public_key();
    key_change.fee = asset( 0, HIVE_SYMBOL );
    fixture2.push_transaction( key_change, init_key );

    for( uint32_t i = 0; i < 3; ++i )
      fixture1.generate_block();
    const block_id_type db1_head = db1.head_block_id();
    witness::block_producer block_producer2( chain_plugin2 );
    std::vector< std::shared_ptr<full_block_type> > with_change;
    for( uint32_t i = 0; i < 4; ++i )
    {
      const uint32_t slot = i == 0 ? 2 : 1;
      const account_name_type witness = db2.get_scheduled_witness( slot );
      with_change.push_back( GENERATE_BLOCK( block_producer2, db2.get_slot_time( slot ), witness,
                                             witness == changing ? new_key : init_key, database::skip_nothing ) );
    }
    const auto& unchecked = with_change[ 1 ];
    BOOST_REQUIRE( unchecked->get_block_header().witness == changing );

    BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, with_change[ 0 ] ) );
    // more than the bound of unchecked blocks at a height, at the height of the block signed with the new key, by a
    // name no witness has
    for( uint32_t i = 0; i <= fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      const auto filler = signed_block_on( with_change[ 0 ]->get_block_id(), "nobody", unchecked->get_block_header().timestamp + i, init_key );
      existing_block_flow_control block_ctrl( filler );
      BOOST_CHECK_NO_THROW( chain_plugin1.push_block( block_ctrl ) );
      BOOST_REQUIRE( block_ctrl.producer_refused() );
      BOOST_REQUIRE( !fixture1.get_block_reader().is_known_block( filler->get_block_id() ) );
    }

    {
      existing_block_flow_control block_ctrl( unchecked );
      BOOST_CHECK_NO_THROW( chain_plugin1.push_block( block_ctrl ) );
      BOOST_CHECK( !block_ctrl.kept_unchecked() );
      BOOST_CHECK( !block_ctrl.refused() );
    }
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( unchecked->get_block_id() ) );
    BOOST_REQUIRE( !chain_plugin1.is_unchecked_block( unchecked->get_block_id() ) );
    BOOST_CHECK( db1.head_block_id() == db1_head );

    for( size_t i = 2; i < with_change.size(); ++i )
      BOOST_CHECK_NO_THROW( PUSH_BLOCK( chain_plugin1, with_change[ i ] ) );
    BOOST_CHECK( db1.head_block_id() == with_change.back()->get_block_id() );
    BOOST_CHECK( !chain_plugin1.is_unchecked_block( unchecked->get_block_id() ) );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// Of two heads of equal height that both make a block irreversible, one checked and one unchecked, the head to switch
/// to is the checked one, whichever of them comes first by block id.
BOOST_FIXTURE_TEST_CASE( checked_head_preferred_to_unchecked_head_of_equal_height, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const witness_schedule_object& wso = db->get_witness_schedule_object();
    // eight of them vote, a ninth produces the checked head without its block counting
    BOOST_REQUIRE_GE( wso.num_scheduled_witnesses, 9u );
    std::vector< const witness_object* > scheduled_witnesses;
    for( uint32_t i = 0; i < 8; ++i )
      scheduled_witnesses.push_back( &db->get_witness( wso.current_shuffled_witnesses[ i ] ) );
    const account_name_type head_producer = wso.current_shuffled_witnesses[ 8 ];
    const unsigned witnesses_required = 8;
    // two of the eight approve the block, the branch on it makes it eight
    const auto root = signed_block_on( block_id_type(), HIVE_INIT_MINER_NAME, fc::time_point_sec( 3 ), init_account_priv_key );
    const auto voted = signed_block_on( root->get_block_id(), "nobody", fc::time_point_sec( 6 ), init_account_priv_key );
    const std::map< account_name_type, block_id_type > fast_confirmations = {
      { scheduled_witnesses[ 6 ]->owner, voted->get_block_id() }, { scheduled_witnesses[ 7 ]->owner, voted->get_block_id() } };
    std::vector< std::shared_ptr< full_block_type > > branch = { root, voted };
    for( uint32_t i = 0; i < 6; ++i )
      branch.push_back( signed_block_on( branch.back()->get_block_id(), scheduled_witnesses[ i ]->owner,
                                         fc::time_point_sec( 9 + 3 * i ), init_account_priv_key ) );
    const fc::time_point_sec head_time( 27 );
    const auto checked_head = signed_block_on( branch.back()->get_block_id(), head_producer, head_time, init_account_priv_key );

    auto block_storage = block_storage_i::create_storage( LEGACY_SINGLE_FILE_BLOCK_LOG, theApp, *thread_pool );
    for( const bool unchecked_first : { true, false } )
      BOOST_TEST_CONTEXT( ( unchecked_first ? "the unchecked head first by id" : "the checked head first by id" ) )
      {
        std::shared_ptr< full_block_type > unchecked_head;
        do
          unchecked_head = signed_block_on( branch.back()->get_block_id(), "nobody", head_time, fc::ecc::private_key::generate() );
        while( ( unchecked_head->get_block_id() < checked_head->get_block_id() ) != unchecked_first );

        sync_block_writer writer( *block_storage, *db, theApp );
        // a state head above every block keeps them all in the fork database without applying any; one taken as built
        // on the state head is not checked as a block of another branch
        const auto push = [&]( const std::shared_ptr< full_block_type >& block, uint32_t skip, bool on_state_head )
        {
          existing_block_flow_control block_ctrl( block );
          const block_id_type state_head = on_state_head ? block->get_block_header().previous : block_id_type();
          writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), state_head, skip, nullptr, nullptr );
          BOOST_REQUIRE( block_ctrl.ignored() );
        };
        std::vector< std::shared_ptr< full_block_type > > blocks( branch.begin(), branch.end() );
        blocks.push_back( checked_head );
        for( const auto& block : blocks )
          push( block, database::skip_merkle_check | database::skip_witness_signature, true );
        // the unchecked head, of another branch, with no state head to check it against
        push( unchecked_head, database::skip_merkle_check, false );
        BOOST_REQUIRE( !writer.is_unchecked_block( checked_head->get_block_id() ) );
        BOOST_REQUIRE( writer.is_unchecked_block( unchecked_head->get_block_id() ) );

        const auto result = writer.find_new_last_irreversible_block( scheduled_witnesses, fast_confirmations, witnesses_required, 1 );
        BOOST_REQUIRE( result );
        BOOST_CHECK_EQUAL( result->new_last_irreversible_block_num, 2u );
        BOOST_REQUIRE( result->new_head_block );
        BOOST_CHECK( result->new_head_block->get_block_id() == checked_head->get_block_id() );
      }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

namespace
{
  /// One side of a network that split: a node, and the witnesses that produce on that side
  class split_side
  {
  public:
    split_side( hived_fixture& fixture, std::set< account_name_type > witnesses, const fc::ecc::private_key& key )
      : _fixture( fixture ), _db( *fixture.db ), _producer( fixture.get_chain_plugin() ), _witnesses( std::move( witnesses ) ),
        _default_key( key ) {}

    /// Produces the block of the slot at @p timestamp, if the witness the node schedules for it is on this side
    void produce_at( fc::time_point_sec timestamp )
    {
      const uint32_t slot = _db.get_slot_at_time( timestamp );
      BOOST_REQUIRE_GT( slot, 0u );
      const account_name_type witness = _db.get_scheduled_witness( slot );
      // the block producer checks the key against the state with the pending change, while the block carrying the
      // change is checked against the key before it: the witness misses the slot
      if( _witnesses.count( witness ) == 0 || _pending_keys.count( witness ) != 0 )
        return;
      GENERATE_BLOCK( _producer, timestamp, witness, key_of( witness ), database::skip_nothing );
      // the block carries the pending key changes, which count from the next block on
      for( const auto& [ name, key ] : _pending_keys )
        _keys.insert_or_assign( name, key );
      _pending_keys.clear();
    }

    /// Gives @p witness the signing key @p key in the next block of this side: by a witness_update_operation (the
    /// witness account's active authority), or with @p by_set_properties, a witness_set_properties_operation (its
    /// signing key)
    void change_key( const account_name_type& witness, const fc::ecc::private_key& key, bool by_set_properties )
    {
      if( by_set_properties )
      {
        witness_set_properties_operation set_properties;
        set_properties.owner = witness;
        set_properties.props[ "key" ] = fc::raw::pack_to_vector( public_key_type( key_of( witness ).get_public_key() ) );
        set_properties.props[ "new_signing_key" ] = fc::raw::pack_to_vector( public_key_type( key.get_public_key() ) );
        _fixture.push_transaction( set_properties, key_of( witness ) );
      }
      else
      {
        witness_update_operation update;
        update.owner = witness;
        update.url = "url";
        update.block_signing_key = key.get_public_key();
        update.fee = asset( 0, HIVE_SYMBOL );
        _fixture.push_transaction( update, _default_key );
      }
      _pending_keys.insert_or_assign( witness, key );
    }

    const fc::ecc::private_key& key_of( const account_name_type& witness ) const
    {
      const auto itr = _keys.find( witness );
      return itr == _keys.end() ? _default_key : itr->second;
    }

  private:
    hived_fixture& _fixture;
    database& _db;
    witness::block_producer _producer;
    std::set< account_name_type > _witnesses;
    fc::ecc::private_key _default_key;
    std::map< account_name_type, fc::ecc::private_key > _keys;
    std::map< account_name_type, fc::ecc::private_key > _pending_keys;
  };

  /// For @p slots slots from the head time of @p db, each side produces the blocks of its witnesses, @p before_slot
  /// called with the slot's number (from 1) before them
  void produce_split( split_side& first, split_side& second, const database& db, uint32_t slots,
                      const std::function< void( uint32_t ) >& before_slot )
  {
    const fc::time_point_sec start = db.head_block_time();
    for( uint32_t i = 1; i <= slots; ++i )
    {
      before_slot( i );
      first.produce_at( start + i * HIVE_BLOCK_INTERVAL );
      second.produce_at( start + i * HIVE_BLOCK_INTERVAL );
    }
  }

  /// Pushes to @p chain, in order, as sync delivers them, the blocks of the chain of @p from above @p fork_point_num;
  /// requires that none is refused, and that once the last block of a schedule group is pushed, none of the group is
  /// stored unchecked (its own blocks carry the blocks kept unchecked as they came, or the chain switched to them);
  /// returns the numbers of the blocks kept unchecked as they came
  std::vector< uint32_t > deliver_chain_above( hived_fixture& from, hive::plugins::chain::chain_plugin& chain, uint32_t fork_point_num )
  {
    std::vector< uint32_t > kept_unchecked;
    for( uint32_t num = fork_point_num + 1; num <= from.db->head_block_num(); ++num )
    {
      const auto block = from.get_block_reader().get_block_by_number( num );
      existing_block_flow_control block_ctrl( block );
      BOOST_REQUIRE_NO_THROW( chain.push_block( block_ctrl ) );
      BOOST_REQUIRE_MESSAGE( !block_ctrl.refused(), "block #" << num << " was refused" );
      if( block_ctrl.kept_unchecked() )
        kept_unchecked.push_back( num );
      if( num % HIVE_MAX_WITNESSES == 0 )
        for( uint32_t in_group = std::max( num - HIVE_MAX_WITNESSES, fork_point_num ) + 1; in_group <= num; ++in_group )
          BOOST_CHECK_MESSAGE( !chain.is_unchecked_block( from.get_block_reader().get_block_by_number( in_group )->get_block_id() ),
                               "block #" << in_group << " is still unchecked after block #" << num );
    }
    return kept_unchecked;
  }

  /// Requires that the blocks of @p block_nums, of a branch leaving the chain at @p fork_point_num, are all of the first
  /// schedule group past the two the schedules there tell exactly, whose order of witnesses is not known before it
  void require_only_in_first_group_past_exact_ones( const std::vector< uint32_t >& block_nums, uint32_t fork_point_num )
  {
    const uint32_t first = ( fork_point_num / HIVE_MAX_WITNESSES + 2 ) * HIVE_MAX_WITNESSES + 1;
    for( const uint32_t num : block_nums )
      BOOST_CHECK_MESSAGE( num >= first && num < first + HIVE_MAX_WITNESSES, "block #" << num << " was kept unchecked" );
  }

  /// The absolute slot of @p timestamp in @p db (dynamic_global_property_object::current_aslot), at or before its head's
  /// time as well
  int64_t absolute_slot_in( const database& db, fc::time_point_sec timestamp )
  {
    return int64_t( db.get_dynamic_global_properties().get_current_aslot() ) +
           int64_t( timestamp.sec_since_epoch() / HIVE_BLOCK_INTERVAL ) -
           int64_t( db.head_block_time().sec_since_epoch() / HIVE_BLOCK_INTERVAL );
  }

  /// The schedule @p db had at block @p fork_point_num that names the witness of block @p block_num of a branch leaving
  /// the chain there: the current one up to the first reshuffle after it, the future one in the next schedule group
  const witness_schedule_object& fork_point_schedule_of( const database& db, uint32_t fork_point_num, uint32_t block_num )
  {
    const uint32_t first_reshuffle = ( fork_point_num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES;
    BOOST_REQUIRE_LE( block_num, first_reshuffle + HIVE_MAX_WITNESSES );
    const witness_schedule_object& now = block_num <= first_reshuffle ? db.get_witness_schedule_object() :
                                                                        db.get_future_witness_schedule_object();
    const witness_schedule_object* wso = db.get_index< witness_schedule_index >().find_at_revision( now.get_id(), fork_point_num );
    BOOST_REQUIRE( wso != nullptr );
    return *wso;
  }

  /// The witness that fork_point_schedule_of() names for the slot of @p timestamp
  account_name_type witness_scheduled_by_fork_point( const database& db, fc::time_point_sec timestamp, uint32_t fork_point_num,
                                                     uint32_t block_num )
  {
    const witness_schedule_object& wso = fork_point_schedule_of( db, fork_point_num, block_num );
    return wso.current_shuffled_witnesses[ absolute_slot_in( db, timestamp ) % wso.num_scheduled_witnesses ];
  }

  /// How a block of another branch was stored
  enum class fork_block_outcome { checked, unchecked, refused, refused_for_producer };

  std::ostream& operator<<( std::ostream& out, fork_block_outcome outcome )
  {
    static const char* const names[] = { "checked", "unchecked", "refused", "refused for its producer" };
    return out << names[ static_cast< int >( outcome ) ];
  }

  /// Pushes @p block, of another branch than the head's and not completing a longer one, to the chain of @p fixture;
  /// how it was stored
  fork_block_outcome push_fork_block( hived_fixture& fixture, const std::shared_ptr<full_block_type>& block )
  {
    existing_block_flow_control block_ctrl( block );
    BOOST_CHECK_NO_THROW( fixture.get_chain_plugin().push_block( block_ctrl ) );
    BOOST_CHECK( !block_ctrl.forked() );
    if( !fixture.get_block_reader().is_known_block( block->get_block_id() ) )
    {
      BOOST_CHECK( block_ctrl.refused() );
      return block_ctrl.producer_refused() ? fork_block_outcome::refused_for_producer : fork_block_outcome::refused;
    }
    BOOST_CHECK( !block_ctrl.refused() );
    if( !fixture.get_chain_plugin().is_unchecked_block( block->get_block_id() ) )
      return fork_block_outcome::checked;
    BOOST_CHECK( block_ctrl.kept_unchecked() );
    return fork_block_outcome::unchecked;
  }

  /// The names of the witnesses in the state of @p db
  std::vector< account_name_type > witness_names( const database& db )
  {
    std::vector< account_name_type > names;
    for( const witness_object& witness : db.get_index< witness_index, by_name >() )
      names.push_back( witness.owner );
    return names;
  }

  /// The witnesses fork_block_checker takes as the top voted ones in the state of @p db: the first
  /// FORK_BLOCK_TOP_VOTED_WITNESSES enabled ones by votes, then name
  std::set< account_name_type > top_voted_witnesses( const database& db )
  {
    std::set< account_name_type > top_voted;
    for( const witness_object& witness : db.get_index< witness_index, by_vote_name >() )
      if( top_voted.size() < FORK_BLOCK_TOP_VOTED_WITNESSES && !witness.is_disabled() )
        top_voted.insert( witness.owner );
    return top_voted;
  }

  /// Whether the current schedule of @p db holds @p witness
  bool is_scheduled( const database& db, const account_name_type& witness )
  {
    const witness_schedule_object& wso = db.get_witness_schedule_object();
    const auto end = wso.current_shuffled_witnesses.begin() + wso.num_scheduled_witnesses;
    return std::find( wso.current_shuffled_witnesses.begin(), end, witness ) != end;
  }
}

/// A network splits for 19 minutes, ten of the 21 witnesses on one side and eleven on the other, and the signing keys of
/// ten witnesses of the longer side change early, half of them by witness_update_operation, half by
/// witness_set_properties_operation: on the longer side, which signs its blocks with the new keys, or on the shorter
/// side, so the node there no longer has the keys the longer side signs its blocks with. Each side's schedules shuffle
/// at their own times. A node of the shorter side gets the longer side's chain, block by block as sync delivers it: it
/// refuses none, keeps none unchecked past the first schedule group after the exactly checked ones, switches to that
/// chain once it is longer, and ends at its head.
BOOST_AUTO_TEST_CASE( long_split_with_signing_key_changes_heals )
{
  try
  {
    for( const bool on_longer_side : { true, false } )
      BOOST_TEST_CONTEXT( "keys changed on the " << ( on_longer_side ? "longer" : "shorter" ) << " side" )
      {
        SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
        auto common_logging_config = fixture1.get_logging_config();
        const auto init_key = fixture1.init_account_priv_key;
        fixture1.generate_blocks( 63 );
        fc::temp_directory dir2( hive::utilities::temp_directory_path() );
        SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
        copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
        const uint32_t fork_point = db1.head_block_num();
        BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

        const std::vector< account_name_type > names = witness_names( db1 );
        BOOST_REQUIRE_EQUAL( names.size(), size_t( HIVE_MAX_WITNESSES ) );
        const std::vector< account_name_type > longer_side( names.begin() + 10, names.end() );
        split_side shorter( fixture1, std::set< account_name_type >( names.begin(), names.begin() + 10 ), init_key );
        split_side longer( fixture2, std::set< account_name_type >( longer_side.begin(), longer_side.end() ), init_key );
        split_side& changing_side = on_longer_side ? longer : shorter;
        const auto new_key = [&]( uint32_t i ) { return fixture2.generate_private_key( "new key " + std::to_string( i ) ); };
        produce_split( shorter, longer, db1, 19 * 60 / HIVE_BLOCK_INTERVAL, [&]( uint32_t slot )
        {
          if( slot <= 10 )
            changing_side.change_key( longer_side[ slot - 1 ], new_key( slot - 1 ), slot % 2 == 0 );
        } );
        BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );
        const database& changed = on_longer_side ? db2 : db1;
        for( uint32_t i = 0; i < 10; ++i )
        {
          BOOST_REQUIRE( changed.get_witness( longer_side[ i ] ).signing_key == public_key_type( new_key( i ).get_public_key() ) );
          BOOST_REQUIRE( db1.get_witness( longer_side[ i ] ).signing_key != db2.get_witness( longer_side[ i ] ).signing_key );
        }

        require_only_in_first_group_past_exact_ones( deliver_chain_above( fixture2, fixture1.get_chain_plugin(), fork_point ),
                                                     fork_point );
        BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
        fixture1.validate_database();
      }
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 39 witnesses splits for half an hour. Where it splits, the 20 elected witnesses are those the init miner
/// votes for, all of them init miners; eighteen witnesses registered without votes and one init miner have none. On
/// the longer side the init miner moves its votes from the nine elected witnesses of the shorter side to nine of the
/// registered ones, whose names come last, so after two reshuffles nine of the witnesses the longer side's schedules
/// name are outside the 20 with the most votes where the network split, and outside the 30 first by votes and name
/// on the shorter side, in an order of their own. A node of the shorter side gets the longer side's chain as sync
/// delivers it: it refuses none, switches to that chain once it is longer, and ends at its head. A group's first
/// blocks may be of more witnesses outside the 20 than of witnesses among them, so they are kept unchecked as they
/// come; the group's own blocks carry them by its last block.
BOOST_AUTO_TEST_CASE( long_split_with_heavy_vote_drift_heals )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    BOOST_REQUIRE( db2.get_witness_schedule_object().median_props.account_creation_fee == fee );

    std::vector< account_name_type > registered;
    for( const std::string prefix : { "backup0", "witness0" } )
      for( uint32_t i = 1; i <= 9; ++i )
      {
        const std::string name = prefix + std::to_string( i );
        fixture1.account_create( name, init_key.get_public_key() );
        fixture1.witness_create( name, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
        registered.push_back( name );
      }
    // the ones votes move to: those whose names come last
    registered.erase( registered.begin(), registered.begin() + 9 );
    std::vector< account_name_type > voted = { HIVE_INIT_MINER_NAME };
    for( uint32_t i = 1; i < 20; ++i )
      voted.push_back( HIVE_INIT_MINER_NAME + std::to_string( i ) );
    for( const account_name_type& witness : voted )
      fixture1.witness_vote( HIVE_INIT_MINER_NAME, witness, init_key );
    fixture1.generate_blocks( 2 * HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );
    for( const account_name_type& witness : voted )
      BOOST_REQUIRE( is_scheduled( db1, witness ) );

    const std::vector< account_name_type > moved_from( voted.begin() + 11, voted.end() );
    BOOST_REQUIRE_EQUAL( moved_from.size(), 9u );
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      if( std::find( moved_from.begin(), moved_from.end(), name ) == moved_from.end() )
        longer_side.insert( name );
    BOOST_REQUIRE_EQUAL( longer_side.size(), 30u );
    split_side shorter( fixture1, std::set< account_name_type >( moved_from.begin(), moved_from.end() ), init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 30 * 60 / HIVE_BLOCK_INTERVAL, [&]( uint32_t slot )
    {
      if( slot == 1 )
        for( uint32_t i = 0; i < moved_from.size(); ++i )
        {
          fixture2.witness_vote( HIVE_INIT_MINER_NAME, moved_from[ i ], init_key, false );
          fixture2.witness_vote( HIVE_INIT_MINER_NAME, registered[ i ], init_key );
        }
    } );
    BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );
    for( const account_name_type& witness : registered )
    {
      BOOST_REQUIRE( is_scheduled( db2, witness ) );
      BOOST_REQUIRE( !is_scheduled( db1, witness ) || db1.get_witness( witness ).schedule == witness_object::timeshare );
    }

    BOOST_CHECK( !deliver_chain_above( fixture2, fixture1.get_chain_plugin(), fork_point ).empty() );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses, with eight more registered without votes, splits for 26 minutes: nine of the 20 elected
/// witnesses and the one outside them on one side, the other eleven on the other. A node of the shorter side gets the
/// longer side's chain as sync delivers it, and before each of its blocks past the exactly checked schedule groups, up
/// to the height of its own head, a block at that height on the same parent by each of the eight registered
/// witnesses, in a slot of the group's order no block of the group below holds. At each height at most one of those
/// is stored as checked, the others kept unchecked, none refused; the longer side's block is stored as checked past the
/// first group after the exactly checked ones, and the node switches to that chain and ends at its head.
BOOST_AUTO_TEST_CASE( long_split_heals_with_blocks_of_registered_witnesses_first_at_each_height )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );

    std::vector< account_name_type > registered;
    for( uint32_t i = 1; i <= 8; ++i )
    {
      const std::string name = "witness0" + std::to_string( i );
      fixture1.account_create( name, init_key.get_public_key() );
      fixture1.witness_create( name, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
      registered.push_back( name );
    }
    fixture1.generate_blocks( HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    for( const account_name_type& witness : registered )
      BOOST_REQUIRE( top_voted.count( witness ) == 0 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
    {
      if( std::find( registered.begin(), registered.end(), name ) != registered.end() )
        continue;
      if( top_voted.count( name ) != 0 && longer_side.size() < 11 )
        longer_side.insert( name );
      else
        shorter_side.insert( name );
    }
    BOOST_REQUIRE_EQUAL( longer_side.size(), 11u );
    BOOST_REQUIRE_EQUAL( shorter_side.size(), 10u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 26 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    const uint32_t shorter_head_num = db1.head_block_num();
    BOOST_REQUIRE_GT( db2.head_block_num(), shorter_head_num );

    const uint32_t first_unscheduled = ( fork_point / HIVE_MAX_WITNESSES + 2 ) * HIVE_MAX_WITNESSES + 1;
    // more heights than the unchecked blocks kept in all, so the switch needs the longer side's blocks checked
    BOOST_REQUIRE_GT( shorter_head_num - first_unscheduled - HIVE_MAX_WITNESSES, fork_database::MAX_UNCHECKED_BLOCKS );
    uint32_t heights_with_checked_registered_block = 0;
    for( uint32_t num = fork_point + 1; num <= db2.head_block_num(); ++num )
      BOOST_TEST_CONTEXT( "block #" << num )
      {
        const auto block = fixture2.get_block_reader().get_block_by_number( num );
        if( num >= first_unscheduled && num <= shorter_head_num )
        {
          // the slots of the group's blocks below, as positions of its order
          const auto parent = fixture2.get_block_reader().get_block_by_number( num - 1 );
          std::set< int64_t > positions;
          for( uint32_t below = num - 1; below > ( ( num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES; --below )
            positions.insert( absolute_slot_in( db1, fixture2.get_block_reader().get_block_by_number( below )->get_block_header().timestamp ) %
                              HIVE_MAX_WITNESSES );
          fc::time_point_sec timestamp = parent->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
          while( positions.count( absolute_slot_in( db1, timestamp ) % HIVE_MAX_WITNESSES ) != 0 )
            timestamp += HIVE_BLOCK_INTERVAL;
          uint32_t checked = 0;
          for( const account_name_type& witness : registered )
          {
            const fork_block_outcome outcome = push_fork_block( fixture1, block_by( parent->get_block_id(), witness, timestamp, init_key ) );
            BOOST_CHECK( outcome == fork_block_outcome::checked || outcome == fork_block_outcome::unchecked );
            checked += outcome == fork_block_outcome::checked ? 1 : 0;
          }
          BOOST_CHECK_LE( checked, MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT );
          heights_with_checked_registered_block += checked;
        }
        existing_block_flow_control block_ctrl( block );
        BOOST_REQUIRE_NO_THROW( fixture1.get_chain_plugin().push_block( block_ctrl ) );
        BOOST_REQUIRE( !block_ctrl.refused() );
        if( num >= first_unscheduled + HIVE_MAX_WITNESSES && num <= shorter_head_num )
          BOOST_CHECK( !block_ctrl.kept_unchecked() && !fixture1.get_chain_plugin().is_unchecked_block( block->get_block_id() ) );
      }
    // the group's order and share let the registered witnesses' blocks pass, but for the place they take
    BOOST_CHECK_GT( heights_with_checked_registered_block, 0u );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses splits for ten minutes: nine of the 20 elected witnesses on one side, the other eleven and
/// the one outside them on the other, so the longer side's chain has a block of a witness outside the top voted ones
/// in each round. A node of the shorter side gets that chain as sync delivers it: none of those blocks is still
/// unchecked once its schedule group's last block is delivered (one that comes first in its group is carried by the
/// group's later blocks), and the node switches to that chain and ends at its head.
BOOST_AUTO_TEST_CASE( long_split_with_block_of_witness_outside_top_voted_each_round_heals )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      ( top_voted.count( name ) != 0 && shorter_side.size() < 9 ? shorter_side : longer_side ).insert( name );
    BOOST_REQUIRE_EQUAL( longer_side.size(), 12u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 10 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );

    const uint32_t past_first_group = ( fork_point / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 1;
    uint32_t of_other_witness = 0;
    for( uint32_t num = past_first_group; num <= db1.head_block_num(); ++num )
      of_other_witness += top_voted.count( fixture2.get_block_reader().get_block_by_number( num )->get_block_header().witness ) == 0;
    BOOST_REQUIRE_GT( of_other_witness, 0u );
    deliver_chain_above( fixture2, fixture1.get_chain_plugin(), fork_point );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses, with one more registered without votes, splits for 12 minutes: nine of the 20 elected
/// witnesses on one side, the other eleven and the one outside them on the other. A node of the shorter side gets the
/// longer side's chain as sync delivers it. Before its first block by the witness outside the elected ones past the
/// first group after the exactly checked ones (not the first of its group), the node gets, on the same parent, a block
/// of the registered witness that passes and is stored as checked, and MAX_UNCHECKED_BLOCKS_PER_HEIGHT blocks kept
/// unchecked, each with a block built on it. The longer side's block is stored, kept unchecked, and marked checked once
/// the next block of its chain builds on it, the registered witness's block kept unchecked in its place; none of the
/// blocks stored before it at its height is checked then, nor any block built on them. The node switches to that chain
/// and ends at its head.
BOOST_AUTO_TEST_CASE( long_split_heals_with_blocks_stored_first_at_height_of_block_outside_top_voted )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );
    const account_name_type registered = "witness01";
    fixture1.account_create( registered, init_key.get_public_key() );
    fixture1.witness_create( registered, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
    fixture1.generate_blocks( HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    BOOST_REQUIRE( top_voted.count( registered ) == 0 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      if( name != registered )
        ( top_voted.count( name ) != 0 && shorter_side.size() < 9 ? shorter_side : longer_side ).insert( name );
    BOOST_REQUIRE_EQUAL( longer_side.size(), 12u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 12 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    const uint32_t shorter_head_num = db1.head_block_num();
    BOOST_REQUIRE_GT( db2.head_block_num(), shorter_head_num );

    const auto block_at = [&]( uint32_t num ) { return fixture2.get_block_reader().get_block_by_number( num ); };
    const auto is_top_voted = [&]( uint32_t num ) { return top_voted.count( block_at( num )->get_block_header().witness ) != 0; };
    const auto group_start = []( uint32_t num ) { return ( ( num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES; };
    // the honest block: below the shorter side's head with the block built on it, past the first group after the
    // exactly checked ones, and with only blocks of top voted witnesses below it in its group
    const uint32_t past_first_group = ( fork_point / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 1;
    uint32_t height = 0;
    for( uint32_t num = past_first_group + 1; num < shorter_head_num && height == 0; ++num )
    {
      if( is_top_voted( num ) || num - 1 == group_start( num ) )
        continue;
      bool below_of_top_voted = true;
      for( uint32_t below = num - 1; below > group_start( num ); --below )
        below_of_top_voted = below_of_top_voted && is_top_voted( below );
      if( below_of_top_voted )
        height = num;
    }
    BOOST_REQUIRE_NE( height, 0u );
    const auto honest = block_at( height );
    const auto parent = block_at( height - 1 );

    const auto push_in_order = [&]( uint32_t num )
    {
      const auto block = block_at( num );
      existing_block_flow_control block_ctrl( block );
      BOOST_REQUIRE_NO_THROW( fixture1.get_chain_plugin().push_block( block_ctrl ) );
      BOOST_REQUIRE_MESSAGE( !block_ctrl.refused(), "block #" << num << " was refused" );
      return block_ctrl.kept_unchecked();
    };
    for( uint32_t num = fork_point + 1; num < height; ++num )
      push_in_order( num );

    // a slot of the group's order no block of the group below holds
    std::set< int64_t > positions;
    for( uint32_t below = height - 1; below > group_start( height ); --below )
      positions.insert( absolute_slot_in( db1, block_at( below )->get_block_header().timestamp ) % HIVE_MAX_WITNESSES );
    fc::time_point_sec timestamp = parent->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
    while( positions.count( absolute_slot_in( db1, timestamp ) % HIVE_MAX_WITNESSES ) != 0 )
      timestamp += HIVE_BLOCK_INTERVAL;
    const auto passing = block_by( parent->get_block_id(), registered, timestamp, init_key );
    BOOST_CHECK_EQUAL( push_fork_block( fixture1, passing ), fork_block_outcome::checked );
    // at the parent's position a round later, named by others: kept unchecked, and so are the blocks built on them
    const fc::time_point_sec round_later = parent->get_block_header().timestamp + HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL;
    std::vector< std::shared_ptr< full_block_type > > stored_first;
    for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      const std::string name = "other" + std::to_string( i );
      stored_first.push_back( block_by( parent->get_block_id(), name, round_later, init_key ) );
      BOOST_CHECK_EQUAL( push_fork_block( fixture1, stored_first.back() ), fork_block_outcome::unchecked );
      stored_first.push_back( block_by( stored_first.back()->get_block_id(), name, round_later + HIVE_BLOCK_INTERVAL, init_key ) );
      BOOST_CHECK_EQUAL( push_fork_block( fixture1, stored_first.back() ), fork_block_outcome::unchecked );
    }

    BOOST_CHECK( push_in_order( height ) );
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( honest->get_block_id() ) );
    push_in_order( height + 1 );
    BOOST_CHECK( !fixture1.get_chain_plugin().is_unchecked_block( honest->get_block_id() ) );
    BOOST_CHECK( fixture1.get_chain_plugin().is_unchecked_block( passing->get_block_id() ) );
    for( uint32_t num = height + 2; num <= db2.head_block_num(); ++num )
      push_in_order( num );
    stored_first.push_back( passing );
    for( const auto& block : stored_first )
      BOOST_CHECK( !fixture1.get_block_reader().is_known_block( block->get_block_id() ) ||
                   fixture1.get_chain_plugin().is_unchecked_block( block->get_block_id() ) );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses, with one more registered without votes, splits for 12 minutes: nine of the 20 elected
/// witnesses and the one outside them on one side, the other eleven on the other. A node of the first side switches to
/// the longer side's chain as sync delivers it, and the blocks of its former chain are blocks of another branch then.
/// One of them by the witness outside the elected ones, past the first group after the exactly checked ones, takes the
/// one place at its height of checked blocks of witnesses outside the top voted ones at the fork point: a block of the
/// registered witness on the same parent, in a slot of the group's order no block below holds, is kept unchecked.
BOOST_AUTO_TEST_CASE( blocks_of_chain_switched_away_from_counted_by_their_witnesses_at_fork_point )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );
    const account_name_type registered = "witness01";
    fixture1.account_create( registered, init_key.get_public_key() );
    fixture1.witness_create( registered, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
    fixture1.generate_blocks( HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      if( name != registered )
        ( top_voted.count( name ) != 0 && longer_side.size() < 11 ? longer_side : shorter_side ).insert( name );
    BOOST_REQUIRE_EQUAL( shorter_side.size(), 10u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 12 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );

    std::map< uint32_t, std::shared_ptr< full_block_type > > former;
    for( uint32_t num = fork_point + 1; num <= db1.head_block_num(); ++num )
      former.emplace( num, fixture1.get_block_reader().get_block_by_number( num ) );
    const auto is_top_voted = [&]( uint32_t num ) { return top_voted.count( former.at( num )->get_block_header().witness ) != 0; };
    const auto group_start = []( uint32_t num ) { return ( ( num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES; };
    const uint32_t past_first_group = ( fork_point / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 1;
    uint32_t height = 0;
    for( uint32_t num = past_first_group + 1; former.count( num ) != 0 && height == 0; ++num )
    {
      if( is_top_voted( num ) || num - 1 == group_start( num ) )
        continue;
      bool below_of_top_voted = true;
      for( uint32_t below = num - 1; below > group_start( num ); --below )
        below_of_top_voted = below_of_top_voted && is_top_voted( below );
      if( below_of_top_voted )
        height = num;
    }
    BOOST_REQUIRE_NE( height, 0u );

    for( uint32_t num = fork_point + 1; num <= db2.head_block_num(); ++num )
    {
      existing_block_flow_control block_ctrl( fixture2.get_block_reader().get_block_by_number( num ) );
      BOOST_REQUIRE_NO_THROW( fixture1.get_chain_plugin().push_block( block_ctrl ) );
      BOOST_REQUIRE_MESSAGE( !block_ctrl.refused(), "block #" << num << " was refused" );
    }
    BOOST_REQUIRE_EQUAL( db1.head_block_id(), db2.head_block_id() );
    const auto outside = former.at( height );
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( outside->get_block_id() ) );
    BOOST_REQUIRE( !fixture1.get_chain_plugin().is_unchecked_block( outside->get_block_id() ) );

    // a slot of the group's order no block of the group below holds
    std::set< int64_t > positions;
    for( uint32_t below = height - 1; below > group_start( height ); --below )
      positions.insert( absolute_slot_in( db1, former.at( below )->get_block_header().timestamp ) % HIVE_MAX_WITNESSES );
    fc::time_point_sec timestamp = former.at( height - 1 )->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
    while( positions.count( absolute_slot_in( db1, timestamp ) % HIVE_MAX_WITNESSES ) != 0 )
      timestamp += HIVE_BLOCK_INTERVAL;
    BOOST_CHECK_EQUAL( push_fork_block( fixture1, block_by( outside->get_block_header().previous, registered, timestamp, init_key ) ),
                       fork_block_outcome::unchecked );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses, with one more registered without votes, splits for 12 minutes: nine of the 20 elected
/// witnesses on one side, the other eleven and the one outside them on the other. A node of the shorter side gets the
/// longer side's chain as sync delivers it. Before the longer side's block by the witness outside the elected ones, past
/// the first group after the exactly checked ones, with only blocks of elected witnesses below it in its group, the node
/// gets on the same parent a block of the registered witness, which takes the one place there of checked blocks of
/// witnesses outside the elected ones, and MAX_UNCHECKED_BLOCKS_PER_HEIGHT blocks kept unchecked, each with a checked
/// block of the registered witness built on it, directly or through blocks kept unchecked, one per height. The longer
/// side's block is held, and stored in the place of one of those blocks: a checked block of a witness outside the elected
/// ones backs no block. Once the next block of its chain builds on it, it takes the registered witness's place at its
/// height; the node switches to that chain and ends at its head. Of the blocks not of the longer side's chain, at most
/// one per height is stored as checked or handed over to be relayed.
BOOST_AUTO_TEST_CASE( long_split_heals_past_unchecked_blocks_under_checked_blocks_of_witness_outside_top_voted )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );
    const account_name_type registered = "witness01";
    fixture1.account_create( registered, init_key.get_public_key() );
    fixture1.witness_create( registered, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
    fixture1.generate_blocks( HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    BOOST_REQUIRE( top_voted.count( registered ) == 0 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      if( name != registered )
        ( top_voted.count( name ) != 0 && shorter_side.size() < 9 ? shorter_side : longer_side ).insert( name );
    BOOST_REQUIRE_EQUAL( longer_side.size(), 12u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 12 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    const uint32_t shorter_head_num = db1.head_block_num();
    BOOST_REQUIRE_GT( db2.head_block_num(), shorter_head_num );

    const uint32_t pins = fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT;
    const auto block_at = [&]( uint32_t num ) { return fixture2.get_block_reader().get_block_by_number( num ); };
    const auto is_top_voted = [&]( uint32_t num ) { return top_voted.count( block_at( num )->get_block_header().witness ) != 0; };
    const auto group_start = []( uint32_t num ) { return ( ( num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES; };
    // the honest block: past the first group after the exactly checked ones, below the shorter side's head with the
    // blocks built on the unchecked ones, with more blocks below it in its group than those built on them, all of top
    // voted witnesses, and room above it in its group for them
    const uint32_t past_first_group = ( fork_point / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 1;
    uint32_t height = 0;
    for( uint32_t num = past_first_group + 1; num + pins < shorter_head_num && height == 0; ++num )
    {
      if( is_top_voted( num ) || num - group_start( num ) <= pins + 1 || num + pins > group_start( num ) + HIVE_MAX_WITNESSES )
        continue;
      bool below_of_top_voted = true;
      for( uint32_t below = num - 1; below > group_start( num ); --below )
        below_of_top_voted = below_of_top_voted && is_top_voted( below );
      if( below_of_top_voted )
        height = num;
    }
    BOOST_REQUIRE_NE( height, 0u );
    const auto honest = block_at( height );
    const auto parent = block_at( height - 1 );

    const auto push_in_order = [&]( uint32_t num )
    {
      const auto block = block_at( num );
      existing_block_flow_control block_ctrl( block );
      BOOST_REQUIRE_NO_THROW( fixture1.get_chain_plugin().push_block( block_ctrl ) );
      BOOST_REQUIRE_MESSAGE( !block_ctrl.refused(), "block #" << num << " was refused" );
      return block_ctrl.kept_unchecked();
    };
    for( uint32_t num = fork_point + 1; num < height; ++num )
      push_in_order( num );

    released_blocks released( fixture1.get_chain_plugin() );
    // the blocks not of the longer side's chain, and of them those stored as checked, by height
    std::set< block_id_type > others;
    std::map< uint32_t, uint32_t > relayed;
    const auto push_other = [&]( const std::shared_ptr< full_block_type >& block, fork_block_outcome expected )
    {
      const fork_block_outcome outcome = push_fork_block( fixture1, block );
      BOOST_CHECK_EQUAL( outcome, expected );
      others.insert( block->get_block_id() );
      if( outcome == fork_block_outcome::checked )
        ++relayed[ block->get_block_num() ];
    };
    const auto position = [&]( fc::time_point_sec timestamp ) { return absolute_slot_in( db1, timestamp ) % HIVE_MAX_WITNESSES; };
    // the first slot after @p after at a position of the group's order not in @p taken
    const auto free_slot_after = [&]( fc::time_point_sec after, const std::set< int64_t >& taken )
    {
      fc::time_point_sec timestamp = after + HIVE_BLOCK_INTERVAL;
      while( taken.count( position( timestamp ) ) != 0 )
        timestamp += HIVE_BLOCK_INTERVAL;
      return timestamp;
    };
    std::set< int64_t > positions;
    for( uint32_t below = height - 1; below > group_start( height ); --below )
      positions.insert( position( block_at( below )->get_block_header().timestamp ) );
    const auto passing = block_by( parent->get_block_id(), registered, free_slot_after( parent->get_block_header().timestamp, positions ),
                                   init_key );
    push_other( passing, fork_block_outcome::checked );
    // at the parent's position a round later, named by others, so kept unchecked, and so are the blocks above them
    const fc::time_point_sec round_later = parent->get_block_header().timestamp + HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL;
    std::vector< std::shared_ptr< full_block_type > > pinned;
    for( uint32_t i = 0; i < pins; ++i )
    {
      const std::string name = "other" + std::to_string( i );
      auto tip = block_by( parent->get_block_id(), name, round_later, init_key );
      push_other( tip, fork_block_outcome::unchecked );
      pinned.push_back( tip );
      std::set< int64_t > taken = positions;
      taken.insert( position( round_later ) );
      for( uint32_t above = 0; above < i; ++above )
      {
        tip = block_by( tip->get_block_id(), name, tip->get_block_header().timestamp + HIVE_BLOCK_INTERVAL, init_key );
        push_other( tip, fork_block_outcome::unchecked );
        taken.insert( position( tip->get_block_header().timestamp ) );
      }
      push_other( block_by( tip->get_block_id(), registered, free_slot_after( tip->get_block_header().timestamp, taken ), init_key ),
                  fork_block_outcome::checked );
    }
    for( const auto& block : pinned )
      BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( block->get_block_id() ) );

    BOOST_CHECK( push_in_order( height ) );
    BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( honest->get_block_id() ) );
    push_in_order( height + 1 );
    BOOST_CHECK( !fixture1.get_chain_plugin().is_unchecked_block( honest->get_block_id() ) );
    BOOST_CHECK( fixture1.get_chain_plugin().is_unchecked_block( passing->get_block_id() ) );
    for( uint32_t num = height + 2; num <= db2.head_block_num(); ++num )
      push_in_order( num );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    for( const block_id_type& id : released.ids )
      if( others.count( id ) != 0 )
        ++relayed[ block_header::num_from_id( id ) ];
    for( const auto& [ num, count ] : relayed )
      BOOST_TEST_CONTEXT( "height #" << num )
        BOOST_CHECK_LE( count, 1u );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A network of 21 witnesses, with one more registered without votes, splits for 12 minutes: nine of the 20 elected
/// witnesses and the one outside them on one side, the other eleven on the other. A node of the first side gets the
/// longer side's chain as sync delivers it. Past the first group after the exactly checked ones: at a height where its
/// own block is of an elected witness, MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT checked blocks of elected witnesses come on
/// the longer side's parent before the longer side's block, which is held; at a height where its own block is of the
/// witness outside the elected ones, a checked block of the registered witness comes before the longer side's. Once the
/// node switched to the longer side's chain, the blocks of its former chain count as blocks of another branch: neither
/// height holds more checked blocks of other branches than their bounds, the former chain's blocks, which their chain
/// builds on, staying checked.
BOOST_AUTO_TEST_CASE( checked_fork_blocks_capped_after_switch )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    // the clean database fixture sets the account creation fee outside of a block: set again, by an update the next
    // block carries, it is set on the copy too
    const HIVE_asset fee = db1.get_witness_schedule_object().median_props.account_creation_fee;
    fixture1.set_account_creation_fee( fee );
    fixture1.generate_block();
    const auto carrier = fixture1.get_block_reader().head_block();
    BOOST_REQUIRE_EQUAL( carrier->get_full_transactions().size(), 1u );
    fixture2.set_account_creation_fee( fee, carrier->get_full_transactions().front()->get_transaction_id() );
    const account_name_type registered = "witness01";
    fixture1.account_create( registered, init_key.get_public_key() );
    fixture1.witness_create( registered, init_key, "url", init_key.get_public_key(), HIVE_asset( 0 ) );
    fixture1.generate_blocks( HIVE_MAX_WITNESSES );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );

    const std::set< account_name_type > top_voted = top_voted_witnesses( db1 );
    BOOST_REQUIRE( top_voted.count( registered ) == 0 );
    std::set< account_name_type > shorter_side;
    std::set< account_name_type > longer_side;
    for( const account_name_type& name : witness_names( db1 ) )
      if( name != registered )
        ( top_voted.count( name ) != 0 && longer_side.size() < 11 ? longer_side : shorter_side ).insert( name );
    BOOST_REQUIRE_EQUAL( shorter_side.size(), 10u );
    split_side shorter( fixture1, shorter_side, init_key );
    split_side longer( fixture2, longer_side, init_key );
    produce_split( shorter, longer, db1, 12 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );

    std::map< uint32_t, std::shared_ptr< full_block_type > > former;
    for( uint32_t num = fork_point + 1; num <= db1.head_block_num(); ++num )
      former.emplace( num, fixture1.get_block_reader().get_block_by_number( num ) );
    const auto block_at = [&]( uint32_t num ) { return fixture2.get_block_reader().get_block_by_number( num ); };
    const auto of_top_voted = [&]( const std::shared_ptr< full_block_type >& block )
    {
      return top_voted.count( block->get_block_header().witness ) != 0;
    };
    const auto group_start = []( uint32_t num ) { return ( ( num - 1 ) / HIVE_MAX_WITNESSES ) * HIVE_MAX_WITNESSES; };
    const uint32_t past_first_group = ( fork_point / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 1;
    // full: the former block of a top voted witness, with few enough blocks below the longer side's in its group to
    // leave MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT other top voted witnesses; outside: the former block of the witness
    // outside them, with a block of the longer side below in its group
    uint32_t full = 0;
    uint32_t outside = 0;
    for( uint32_t num = past_first_group; former.count( num ) != 0 && ( full == 0 || outside == 0 ); ++num )
    {
      if( !of_top_voted( block_at( num ) ) )
        continue;
      if( full == 0 && of_top_voted( former.at( num ) ) &&
          num - group_start( num ) + MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT <= FORK_BLOCK_TOP_VOTED_WITNESSES )
        full = num;
      else if( outside == 0 && !of_top_voted( former.at( num ) ) && num - 1 > group_start( num ) )
        outside = num;
    }
    BOOST_REQUIRE_NE( full, 0u );
    BOOST_REQUIRE_NE( outside, 0u );

    const auto position = [&]( fc::time_point_sec timestamp ) { return absolute_slot_in( db1, timestamp ) % HIVE_MAX_WITNESSES; };
    // the blocks of the longer side's chain below block @p num in its group: their positions and witnesses
    const auto below_in_group = [&]( uint32_t num, std::set< int64_t >& positions, std::set< account_name_type >& witnesses )
    {
      for( uint32_t below = num - 1; below > group_start( num ); --below )
      {
        positions.insert( position( block_at( below )->get_block_header().timestamp ) );
        witnesses.insert( block_at( below )->get_block_header().witness );
      }
    };
    // on the longer side's parent, in slots after its own at positions no block below holds, by witnesses none names
    const auto other_blocks_at = [&]( uint32_t num, const std::vector< account_name_type >& candidates, uint32_t count )
    {
      std::set< int64_t > positions;
      std::set< account_name_type > witnesses{ block_at( num )->get_block_header().witness };
      below_in_group( num, positions, witnesses );
      std::vector< std::shared_ptr< full_block_type > > blocks;
      fc::time_point_sec timestamp = block_at( num - 1 )->get_block_header().timestamp;
      for( const account_name_type& witness : candidates )
      {
        if( blocks.size() == count )
          break;
        if( witnesses.count( witness ) != 0 )
          continue;
        timestamp += HIVE_BLOCK_INTERVAL;
        while( positions.count( position( timestamp ) ) != 0 )
          timestamp += HIVE_BLOCK_INTERVAL;
        blocks.push_back( block_by( block_at( num - 1 )->get_block_id(), witness, timestamp, init_key ) );
      }
      BOOST_REQUIRE_EQUAL( blocks.size(), count );
      return blocks;
    };
    const auto at_full = other_blocks_at( full, std::vector< account_name_type >( top_voted.begin(), top_voted.end() ),
                                          MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT );
    const auto at_outside = other_blocks_at( outside, { registered }, 1 );

    for( uint32_t num = fork_point + 1; num <= db2.head_block_num(); ++num )
    {
      for( const auto& block : num == full ? at_full : num == outside ? at_outside : std::vector< std::shared_ptr< full_block_type > >() )
        BOOST_CHECK_EQUAL( push_fork_block( fixture1, block ), fork_block_outcome::checked );
      existing_block_flow_control block_ctrl( block_at( num ) );
      BOOST_REQUIRE_NO_THROW( fixture1.get_chain_plugin().push_block( block_ctrl ) );
      BOOST_REQUIRE_MESSAGE( !block_ctrl.refused(), "block #" << num << " was refused" );
      if( num == full )
        BOOST_CHECK( block_ctrl.kept_unchecked() );
    }
    BOOST_REQUIRE_EQUAL( db1.head_block_id(), db2.head_block_id() );

    const auto checked = [&]( const std::vector< std::shared_ptr< full_block_type > >& blocks )
    {
      return static_cast< uint32_t >( std::count_if( blocks.begin(), blocks.end(), [&]( const std::shared_ptr< full_block_type >& block )
      {
        return fixture1.get_block_reader().is_known_block( block->get_block_id() ) &&
               !fixture1.get_chain_plugin().is_unchecked_block( block->get_block_id() );
      } ) );
    };
    std::vector< std::shared_ptr< full_block_type > > of_full = at_full;
    of_full.push_back( former.at( full ) );
    BOOST_CHECK_LE( checked( of_full ), MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT );
    BOOST_CHECK_EQUAL( checked( { former.at( full ) } ), 1u );
    std::vector< std::shared_ptr< full_block_type > > of_outside = at_outside;
    of_outside.push_back( former.at( outside ) );
    BOOST_CHECK_LE( checked( of_outside ), MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT );
    BOOST_CHECK_EQUAL( checked( { former.at( outside ) } ), 1u );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A fork of two blocks leaving the chain one or two blocks below a block number that is a multiple of 21, where the
/// schedule is shuffled, while the chain went past that reshuffle, is stored as checked: the branch's block of that
/// number is checked against the schedule in force where the branch leaves the chain, the next one against the future
/// schedule there, which the reshuffle made the current one.
BOOST_FIXTURE_TEST_CASE( two_block_fork_across_reshuffle_stored_checked, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    for( const uint32_t below_reshuffle : { 1u, 2u } )
      BOOST_TEST_CONTEXT( "fork point " << below_reshuffle << " below a reshuffle" )
      {
        while( ( db->head_block_num() + below_reshuffle ) % HIVE_MAX_WITNESSES != 0 )
          generate_block();
        const auto fork_point = get_block_reader().head_block();
        const uint32_t fork_point_num = fork_point->get_block_num();
        generate_blocks( 3 );
        BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
        const block_id_type head = db->head_block_id();

        // a slot later than the chain, so the branch differs from it
        block_id_type previous = fork_point->get_block_id();
        fc::time_point_sec timestamp = fork_point->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
        for( uint32_t num = fork_point_num + 1; num <= fork_point_num + 2; ++num )
        {
          timestamp += HIVE_BLOCK_INTERVAL;
          const auto block = block_by( previous, witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num ),
                                       timestamp, init_account_priv_key );
          BOOST_CHECK_EQUAL( push_fork_block( *this, block ), fork_block_outcome::checked );
          previous = block->get_block_id();
        }
        BOOST_CHECK( db->head_block_id() == head );
      }
  }
  FC_LOG_AND_RETHROW()
}

/// A branch leaving the chain two blocks below a reshuffle, while the chain (where ten witnesses produce) went past two
/// more, is checked in its first two schedule groups against the schedules where it leaves the chain: the current one
/// up to the reshuffle, the future one in the next group. In either group a block in the slot of the branch's block
/// by another witness, the one the head's schedule names for that slot or the one of the next slot, is refused for its
/// producer, and so is a block built on it; the branch's blocks are stored as checked. Past those groups, a block of a
/// witness at another position of its schedule group than in a block before is kept unchecked, without a refusal.
BOOST_FIXTURE_TEST_CASE( fork_blocks_of_first_two_groups_checked_against_fork_point_schedules, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    while( db->head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
    const std::vector< account_name_type > names = witness_names( *db );
    split_side chain( *this, std::set< account_name_type >( names.begin(), names.begin() + 10 ), init_account_priv_key );
    for( uint32_t slot = 1; db->head_block_num() < first_unscheduled + 10; ++slot )
      chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();

    // a slot later than the chain's first block, so the branch differs from it
    fc::time_point_sec timestamp = get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
    std::vector< std::shared_ptr< full_block_type > > branch{ fork_point };
    for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
    {
      timestamp += HIVE_BLOCK_INTERVAL;
      const account_name_type scheduled = witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num );
      if( num == fork_point_num + 1 || num == fork_point_num + 5 )
        BOOST_TEST_CONTEXT( "block #" << num )
        {
          account_name_type other = witness_scheduled_at( *db, timestamp );
          if( other == scheduled )
            other = witness_scheduled_by_fork_point( *db, timestamp + HIVE_BLOCK_INTERVAL, fork_point_num, num );
          BOOST_REQUIRE( other != scheduled );
          const auto refused = block_by( branch.back()->get_block_id(), other, timestamp, init_account_priv_key );
          BOOST_CHECK_EQUAL( push_fork_block( *this, refused ), fork_block_outcome::refused_for_producer );
          BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( refused->get_block_id(), scheduled, timestamp + HIVE_BLOCK_INTERVAL,
                                                               init_account_priv_key ) ), fork_block_outcome::refused );
        }
      branch.push_back( block_by( branch.back()->get_block_id(), scheduled, timestamp, init_account_priv_key ) );
      BOOST_CHECK_EQUAL( push_fork_block( *this, branch.back() ), fork_block_outcome::checked );
    }

    // past the exact groups: a block of a witness, then one of that witness in the next slot
    timestamp += HIVE_BLOCK_INTERVAL;
    const account_name_type witness = branch[ 1 ]->get_block_header().witness;
    const auto first = block_by( branch.back()->get_block_id(), witness, timestamp, init_account_priv_key );
    BOOST_CHECK_EQUAL( push_fork_block( *this, first ), fork_block_outcome::checked );
    BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( first->get_block_id(), witness, timestamp + HIVE_BLOCK_INTERVAL,
                                                         init_account_priv_key ) ), fork_block_outcome::unchecked );
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

/// The key a block of another branch must be signed with is the last one set for its witness on the branch below it,
/// else the one it had where the branch leaves the chain. A witness_update_operation authorized by the witness account
/// sets it, from the next block on; so does a witness_set_properties_operation whose 'key' is the witness's key then
/// and signed the transaction. A key the branch rotated away from, the key at the fork point after a change, a key set
/// by a witness_set_properties_operation whose 'key' the branch rotated away from, by a transaction replayed on the
/// branch, by an expired transaction, or by a witness_update_operation the witness account didn't sign doesn't count:
/// a block signed with it is kept unchecked, not refused. The blocks signed with the key in force are stored as checked.
BOOST_FIXTURE_TEST_CASE( fork_block_key_in_force_is_the_last_set_on_its_branch, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    while( db->head_block_num() % HIVE_MAX_WITNESSES != 1 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    generate_blocks( 8 );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();
    // a slot later than the chain, so the branch differs from it; all of it in the fork point's schedule group
    const fc::time_point_sec first_time = fork_point->get_block_header().timestamp + 2 * HIVE_BLOCK_INTERVAL;
    const fc::time_point_sec second_time = first_time + HIVE_BLOCK_INTERVAL;
    const uint32_t lap = HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL;
    const account_name_type first_witness = witness_scheduled_by_fork_point( *db, first_time, fork_point_num, fork_point_num + 1 );
    const account_name_type second = witness_scheduled_by_fork_point( *db, second_time, fork_point_num, fork_point_num + 2 );
    BOOST_REQUIRE( first_witness != second );
    BOOST_REQUIRE_EQUAL( uint32_t( fork_point_schedule_of( *db, fork_point_num, fork_point_num + 7 ).num_scheduled_witnesses ),
                         uint32_t( HIVE_MAX_WITNESSES ) );

    const auto pack = serialization_mode_controller::get_current_pack();
    const auto transaction_of = [&]( const operation& op, const fc::ecc::private_key& signer,
                                     fc::time_point_sec expiration = fc::time_point_sec() )
    {
      signed_transaction trx;
      trx.operations.push_back( op );
      trx.set_reference_block( fork_point->get_block_id() );
      trx.set_expiration( expiration == fc::time_point_sec() ? db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 : expiration );
      full_transaction_ptr full_transaction = full_transaction_type::create_from_signed_transaction( trx, pack, false );
      full_transaction->sign_transaction( std::vector< fc::ecc::private_key >{ signer }, db->get_chain_id(), pack );
      return full_transaction;
    };
    const auto update_of = [&]( const fc::ecc::private_key& key, const fc::ecc::private_key& signer,
                                fc::time_point_sec expiration = fc::time_point_sec() )
    {
      witness_update_operation update;
      update.owner = second;
      update.url = "url";
      update.block_signing_key = key.get_public_key();
      update.fee = asset( 0, HIVE_SYMBOL );
      return transaction_of( update, signer, expiration );
    };
    const auto set_properties_of = [&]( const fc::ecc::private_key& key, const fc::ecc::private_key& new_key )
    {
      witness_set_properties_operation set_properties;
      set_properties.owner = second;
      set_properties.props[ "key" ] = fc::raw::pack_to_vector( public_key_type( key.get_public_key() ) );
      set_properties.props[ "new_signing_key" ] = fc::raw::pack_to_vector( public_key_type( new_key.get_public_key() ) );
      return transaction_of( set_properties, key );
    };
    std::vector< fc::ecc::private_key > keys;
    for( uint32_t i = 0; i < 8; ++i )
      keys.push_back( generate_private_key( "signing key " + std::to_string( i ) ) );
    const fc::ecc::private_key& init_key = init_account_priv_key;

    // each height: blocks of the second witness signed with keys that are not in force, then the one that is, which
    // carries @p transactions; the next height builds on that one
    const full_transaction_ptr first_change = update_of( keys[ 1 ], init_key );
    std::shared_ptr< full_block_type > tip = block_by( fork_point->get_block_id(), first_witness, first_time, init_key,
                                                       { first_change } );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, tip ), fork_block_outcome::checked );
    fc::time_point_sec timestamp = second_time;
    const auto next_height = [&]( const std::vector< fc::ecc::private_key >& not_in_force, const fc::ecc::private_key& in_force,
                                  const std::vector< full_transaction_ptr >& transactions )
    {
      for( const fc::ecc::private_key& key : not_in_force )
        BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( tip->get_block_id(), second, timestamp, key ) ),
                           fork_block_outcome::unchecked );
      tip = block_by( tip->get_block_id(), second, timestamp, in_force, transactions );
      BOOST_CHECK_EQUAL( push_fork_block( *this, tip ), fork_block_outcome::checked );
      timestamp += lap;
    };
    // a key set counts from the next block on, so the block carrying a change is signed with the key before it
    BOOST_TEST_CONTEXT( "after witness_update_operation" )
      next_height( { init_key, keys[ 2 ] }, keys[ 1 ], { update_of( keys[ 2 ], init_key ) } );
    BOOST_TEST_CONTEXT( "after a rotation" )
      next_height( { keys[ 1 ], init_key }, keys[ 2 ], { set_properties_of( keys[ 1 ], keys[ 3 ] ) } );
    BOOST_TEST_CONTEXT( "after witness_set_properties_operation with a key rotated away from" )
      next_height( { keys[ 3 ] }, keys[ 2 ], { set_properties_of( keys[ 2 ], keys[ 4 ] ) } );
    BOOST_TEST_CONTEXT( "after witness_set_properties_operation with the key in force" )
      next_height( { keys[ 2 ] }, keys[ 4 ], { first_change, update_of( keys[ 5 ], init_key, fork_point->get_block_header().timestamp ),
                                               update_of( keys[ 6 ], keys[ 6 ] ) } );
    BOOST_TEST_CONTEXT( "after a replayed, an expired and an unauthorized change" )
      next_height( { keys[ 1 ], keys[ 5 ], keys[ 6 ] }, keys[ 4 ], {} );
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

/// Nine witnesses registered by their own accounts, with keys of their own and no votes, outside the 20 with the most
/// votes. A branch leaving the chain two blocks below a reshuffle (the chain going on with ten witnesses) through its
/// first two schedule groups by the witnesses the schedules there name: a block of a registered witness in the first
/// group is refused for its producer. Past those groups, the blocks of one registered witness signing its position in
/// every round of the schedule are kept unchecked, and so are those of the nine signing theirs, in the group past the
/// exact ones and in the next; none is refused. A group whose blocks alternate between witnesses among the 20 and
/// registered ones is stored as checked, and so are the first two blocks of the next group; a third block of that
/// group, of a registered witness, is kept unchecked: only the group's own blocks count, not the group before. A block
/// past the exact groups carrying a witness_update_operation for an account that is no witness, not signed by that
/// account, makes it no witness, but names it: a block of that account built on it is kept unchecked, not refused.
BOOST_FIXTURE_TEST_CASE( free_witnesses_do_not_carry_a_branch, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    std::vector< account_name_type > registered;
    std::map< account_name_type, fc::ecc::private_key > keys;
    for( uint32_t i = 1; i <= 9; ++i )
    {
      const std::string name = "witness0" + std::to_string( i );
      const fc::ecc::private_key key = generate_private_key( name );
      account_create( name, key.get_public_key() );
      witness_create( name, key, "url", key.get_public_key(), HIVE_asset( 0 ) );
      registered.push_back( name );
      keys.emplace( name, key );
    }
    const account_name_type no_witness = "nowitness";
    account_create( no_witness, generate_private_key( no_witness ).get_public_key() );
    const auto key_of = [&]( const account_name_type& witness )
    {
      const auto itr = keys.find( witness );
      return itr == keys.end() ? init_account_priv_key : itr->second;
    };
    generate_block();
    while( db->head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
    // the 20 with the most votes: none has votes, so the first 20 enabled ones by name
    std::vector< account_name_type > top_voted;
    for( const witness_object& witness : db->get_index< witness_index, by_vote_name >() )
      if( top_voted.size() < HIVE_MAX_VOTED_WITNESSES_HF17 && !witness.is_disabled() )
        top_voted.push_back( witness.owner );
    for( const account_name_type& witness : registered )
      BOOST_REQUIRE( std::find( top_voted.begin(), top_voted.end(), witness ) == top_voted.end() );
    std::vector< account_name_type > chain_witnesses( top_voted.begin(), top_voted.begin() + 10 );
    split_side chain( *this, std::set< account_name_type >( chain_witnesses.begin(), chain_witnesses.end() ), init_account_priv_key );
    for( uint32_t slot = 1; db->head_block_num() < first_unscheduled + 2 * HIVE_MAX_WITNESSES + 10; ++slot )
      chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();

    // the exactly checked groups, a slot later than the chain's first block
    fc::time_point_sec timestamp = get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
    std::shared_ptr< full_block_type > exact_tip = fork_point;
    for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
    {
      timestamp += HIVE_BLOCK_INTERVAL;
      const account_name_type scheduled = witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num );
      if( num == fork_point_num + 1 )
      {
        const account_name_type& other = scheduled == registered[ 0 ] ? registered[ 1 ] : registered[ 0 ];
        BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( exact_tip->get_block_id(), other, timestamp, key_of( other ) ) ),
                           fork_block_outcome::refused_for_producer );
      }
      exact_tip = block_by( exact_tip->get_block_id(), scheduled, timestamp, key_of( scheduled ) );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, exact_tip ), fork_block_outcome::checked );
    }

    // past them, on the exactly checked groups: blocks in the slots of @p slots, by the witnesses @p witness_of_slot names
    const fc::time_point_sec exact_tip_time = exact_tip->get_block_header().timestamp;
    const uint32_t lap = HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL;
    const auto branch_past_exact_groups = [&]( uint32_t count, const std::function< fc::time_point_sec( uint32_t ) >& time_of,
                                               const std::function< account_name_type( uint32_t ) >& witness_of,
                                               fork_block_outcome expected )
    {
      std::shared_ptr< full_block_type > tip = exact_tip;
      for( uint32_t i = 0; i < count; ++i )
        BOOST_TEST_CONTEXT( "block #" << tip->get_block_num() + 1 )
        {
          tip = block_by( tip->get_block_id(), witness_of( i ), time_of( i ), key_of( witness_of( i ) ) );
          BOOST_CHECK_EQUAL( push_fork_block( *this, tip ), expected );
        }
      return tip;
    };
    // the group past the exact ones and two blocks of the next
    const uint32_t two_groups = HIVE_MAX_WITNESSES + 2;
    BOOST_TEST_CONTEXT( "one registered witness, a block every round" )
      branch_past_exact_groups( two_groups,
        [&]( uint32_t i ) { return exact_tip_time + HIVE_BLOCK_INTERVAL + i * lap; },
        [&]( uint32_t ) { return registered[ 0 ]; }, fork_block_outcome::unchecked );
    BOOST_TEST_CONTEXT( "nine registered witnesses, each a block every round" )
      branch_past_exact_groups( two_groups,
        [&]( uint32_t i ) { return exact_tip_time + ( 2 + i % 9 ) * HIVE_BLOCK_INTERVAL + ( i / 9 ) * lap; },
        [&]( uint32_t i ) { return registered[ i % 9 ]; }, fork_block_outcome::unchecked );
    // in a slot of each position of the group: odd ones of registered witnesses, the others of the 20, then a round more
    const auto alternating = [&]( uint32_t i ) -> account_name_type
    {
      const uint32_t position = i % HIVE_MAX_WITNESSES;
      if( position % 2 == 1 && position / 2 < registered.size() )
        return registered[ position / 2 ];
      return top_voted[ position < 2 * registered.size() ? position / 2 : position - registered.size() ];
    };
    std::shared_ptr< full_block_type > alternating_tip;
    BOOST_TEST_CONTEXT( "witnesses of the 20 and registered ones alternating" )
      alternating_tip = branch_past_exact_groups( two_groups,
        [&]( uint32_t i ) { return exact_tip_time + ( 1 + i ) * HIVE_BLOCK_INTERVAL; }, alternating, fork_block_outcome::checked );
    BOOST_TEST_CONTEXT( "a group after one the top voted witnesses carry" )
    {
      // the group's blocks so far: one of the 20, one of a registered witness
      const account_name_type& outsider = registered[ 1 ];
      BOOST_REQUIRE( ( alternating( two_groups - 1 ) != outsider && alternating( two_groups - 2 ) != outsider ) );
      BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( alternating_tip->get_block_id(), outsider,
                                                           exact_tip_time + ( 1 + two_groups ) * HIVE_BLOCK_INTERVAL,
                                                           key_of( outsider ) ) ),
                         fork_block_outcome::unchecked );
    }
    BOOST_TEST_CONTEXT( "a witness_update_operation its account didn't sign" )
    {
      witness_update_operation update;
      update.owner = no_witness;
      update.url = "url";
      update.block_signing_key = init_account_pub_key;
      update.fee = asset( 0, HIVE_SYMBOL );
      signed_transaction trx;
      trx.operations.push_back( update );
      trx.set_reference_block( fork_point->get_block_id() );
      trx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
      const auto pack = serialization_mode_controller::get_current_pack();
      full_transaction_ptr unauthorized = full_transaction_type::create_from_signed_transaction( trx, pack, false );
      unauthorized->sign_transaction( std::vector< fc::ecc::private_key >{ init_account_priv_key }, db->get_chain_id(), pack );
      // not the witness of the alternating branch's block at its height
      const auto carrier = block_by( exact_tip->get_block_id(), top_voted[ 1 ], exact_tip_time + HIVE_BLOCK_INTERVAL,
                                     init_account_priv_key, { unauthorized } );
      BOOST_CHECK_EQUAL( push_fork_block( *this, carrier ), fork_block_outcome::checked );
      BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( carrier->get_block_id(), no_witness,
                                                           exact_tip_time + 2 * HIVE_BLOCK_INTERVAL, init_account_priv_key ) ),
                         fork_block_outcome::unchecked );
    }
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

/// At one height, blocks of other branches that pass their check are stored as checked up to
/// MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT of top voted witnesses, the block of the chain there not counted; one more of a top
/// voted witness is kept unchecked. A second block of one witness at that height is kept unchecked as well.
BOOST_FIXTURE_TEST_CASE( checked_fork_blocks_at_one_height_capped, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const auto head = get_block_reader().head_block();
    const uint32_t fork_point_num = head->get_block_num() - 1;
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const std::set< account_name_type > top_voted = top_voted_witnesses( *db );
    // a block on the head's parent, in a later slot than the head, by the witness scheduled there
    const auto sibling = [&]( uint32_t slots_later )
    {
      const fc::time_point_sec timestamp = head->get_block_header().timestamp + slots_later * HIVE_BLOCK_INTERVAL;
      return block_by( head->get_block_header().previous,
                       witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, head->get_block_num() ), timestamp,
                       init_account_priv_key );
    };
    const auto is_top_voted = [&]( const std::shared_ptr<full_block_type>& block )
    {
      return top_voted.count( block->get_block_header().witness ) != 0;
    };

    const auto first = sibling( 1 );
    BOOST_CHECK_EQUAL( push_fork_block( *this, first ), fork_block_outcome::checked );
    const auto second_of_witness = sibling( 1 + HIVE_MAX_WITNESSES );
    BOOST_REQUIRE( second_of_witness->get_block_header().witness == first->get_block_header().witness );
    BOOST_CHECK_EQUAL( push_fork_block( *this, second_of_witness ), fork_block_outcome::unchecked );
    // one witness of the schedule may be outside the top voted ones: its block has a place of its own
    uint32_t of_top_voted = is_top_voted( first ) ? 1 : 0;
    uint32_t slots_later = 2;
    for( ; of_top_voted < MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT; ++slots_later )
    {
      const auto block = sibling( slots_later );
      BOOST_CHECK_EQUAL( push_fork_block( *this, block ), fork_block_outcome::checked );
      of_top_voted += is_top_voted( block ) ? 1 : 0;
    }
    while( !is_top_voted( sibling( slots_later ) ) )
      ++slots_later;
    BOOST_REQUIRE_LT( slots_later, uint32_t( HIVE_MAX_WITNESSES ) );
    BOOST_CHECK_EQUAL( push_fork_block( *this, sibling( slots_later ) ), fork_block_outcome::unchecked );
    BOOST_CHECK( db->head_block_id() == head->get_block_id() );
  }
  FC_LOG_AND_RETHROW()
}

/// Past the exactly checked schedule groups, at the first height of a group, two blocks of other branches by two
/// witnesses outside the top voted ones are kept unchecked (the group has no block of a top voted witness yet). A block
/// of a top voted witness built on the first carries it: it is marked checked, taking the one place at its height of
/// checked blocks of witnesses outside the top voted ones. One built on the second leaves it unchecked, that place
/// taken, without a refusal. A block of a top voted witness at that height is still stored as checked.
BOOST_FIXTURE_TEST_CASE( promoted_fork_block_of_other_witness_takes_its_place_at_its_height, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    std::vector< account_name_type > registered;
    for( uint32_t i = 1; i <= 2; ++i )
    {
      const std::string name = "witness0" + std::to_string( i );
      account_create( name, init_account_pub_key );
      witness_create( name, init_account_priv_key, "url", init_account_pub_key, HIVE_asset( 0 ) );
      registered.push_back( name );
    }
    generate_block();
    while( db->head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
    const std::set< account_name_type > top_voted_set = top_voted_witnesses( *db );
    const std::vector< account_name_type > top_voted( top_voted_set.begin(), top_voted_set.end() );
    for( const account_name_type& witness : registered )
      BOOST_REQUIRE( top_voted_set.count( witness ) == 0 );
    split_side chain( *this, std::set< account_name_type >( top_voted.begin(), top_voted.begin() + 10 ), init_account_priv_key );
    for( uint32_t slot = 1; db->head_block_num() < first_unscheduled + HIVE_MAX_WITNESSES; ++slot )
      chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();

    // the exactly checked groups, a slot later than the chain's first block
    fc::time_point_sec timestamp = get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
    std::shared_ptr< full_block_type > exact_tip = fork_point;
    for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
    {
      timestamp += HIVE_BLOCK_INTERVAL;
      exact_tip = block_by( exact_tip->get_block_id(), witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num ),
                            timestamp, init_account_priv_key );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, exact_tip ), fork_block_outcome::checked );
    }
    BOOST_REQUIRE_EQUAL( exact_tip->get_block_num() % HIVE_MAX_WITNESSES, 0u );

    const auto later = [&]( uint32_t slots ) { return timestamp + slots * HIVE_BLOCK_INTERVAL; };
    const auto promoted = block_by( exact_tip->get_block_id(), registered[ 0 ], later( 1 ), init_account_priv_key );
    const auto left_unchecked = block_by( exact_tip->get_block_id(), registered[ 1 ], later( 2 ), init_account_priv_key );
    BOOST_CHECK_EQUAL( push_fork_block( *this, promoted ), fork_block_outcome::unchecked );
    BOOST_CHECK_EQUAL( push_fork_block( *this, left_unchecked ), fork_block_outcome::unchecked );
    BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( promoted->get_block_id(), top_voted[ 0 ], later( 3 ),
                                                         init_account_priv_key ) ), fork_block_outcome::checked );
    BOOST_CHECK( !get_chain_plugin().is_unchecked_block( promoted->get_block_id() ) );
    BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( left_unchecked->get_block_id(), top_voted[ 1 ], later( 4 ),
                                                         init_account_priv_key ) ), fork_block_outcome::checked );
    BOOST_CHECK( get_chain_plugin().is_unchecked_block( left_unchecked->get_block_id() ) );
    BOOST_CHECK_EQUAL( push_fork_block( *this, block_by( exact_tip->get_block_id(), top_voted[ 2 ], later( 5 ),
                                                         init_account_priv_key ) ), fork_block_outcome::checked );
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

/// Past the exactly checked schedule groups, two branches leave one block of a top voted witness on the tip of the
/// exactly checked groups, each with blocks of the same three witnesses outside the top voted ones, then two blocks of
/// top voted witnesses; the height of the first of those holds checked blocks of seven top voted witnesses of another
/// branch already. All of them are pushed before the block they build on: as it is stored they link, each kept
/// unchecked as it comes but for the first block of a witness outside the top voted ones and the last block of each
/// branch, which carries the blocks below it in its group. As they are marked checked, each height holds at most
/// MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT checked blocks of witnesses outside the top voted ones and
/// MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT of top voted ones, and one of the two branches is checked as a whole.
BOOST_FIXTURE_TEST_CASE( fork_blocks_promoted_in_one_push_stay_within_the_places_at_their_heights, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    std::vector< account_name_type > registered;
    for( uint32_t i = 1; i <= 3; ++i )
    {
      const std::string name = "witness0" + std::to_string( i );
      account_create( name, init_account_pub_key );
      witness_create( name, init_account_priv_key, "url", init_account_pub_key, HIVE_asset( 0 ) );
      registered.push_back( name );
    }
    generate_block();
    while( db->head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
    const std::set< account_name_type > top_voted_set = top_voted_witnesses( *db );
    const std::vector< account_name_type > top_voted( top_voted_set.begin(), top_voted_set.end() );
    BOOST_REQUIRE_EQUAL( top_voted.size(), FORK_BLOCK_TOP_VOTED_WITNESSES );
    for( const account_name_type& witness : registered )
      BOOST_REQUIRE( top_voted_set.count( witness ) == 0 );
    split_side chain( *this, std::set< account_name_type >( top_voted.begin(), top_voted.begin() + 10 ), init_account_priv_key );
    for( uint32_t slot = 1; db->head_block_num() < first_unscheduled + HIVE_MAX_WITNESSES; ++slot )
      chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();

    // the exactly checked groups, a slot later than the chain's first block
    fc::time_point_sec timestamp = get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
    std::shared_ptr< full_block_type > exact_tip = fork_point;
    for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
    {
      timestamp += HIVE_BLOCK_INTERVAL;
      exact_tip = block_by( exact_tip->get_block_id(), witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num ),
                            timestamp, init_account_priv_key );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, exact_tip ), fork_block_outcome::checked );
    }
    BOOST_REQUIRE_EQUAL( exact_tip->get_block_num() % HIVE_MAX_WITNESSES, 0u );
    const auto block_on = [&]( const std::shared_ptr< full_block_type >& parent, const account_name_type& witness,
                               uint32_t slots_later )
    {
      return block_by( parent->get_block_id(), witness, timestamp + slots_later * HIVE_BLOCK_INTERVAL, init_account_priv_key );
    };

    std::shared_ptr< full_block_type > other_tip = exact_tip;
    for( uint32_t i = 0; i < 4; ++i )
    {
      other_tip = block_on( other_tip, top_voted[ i ], 1 + i );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, other_tip ), fork_block_outcome::checked );
    }
    std::vector< std::shared_ptr< full_block_type > > at_fifth_height;
    for( uint32_t i = 0; i + 1 < MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT; ++i )
    {
      at_fifth_height.push_back( block_on( other_tip, top_voted[ 4 + i ], 6 + i ) );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, at_fifth_height.back() ), fork_block_outcome::checked );
    }

    const auto first = block_on( exact_tip, top_voted[ 11 ], 1 );
    std::vector< std::vector< std::shared_ptr< full_block_type > > > branches;
    for( uint32_t b = 0; b < 2; ++b )
    {
      std::vector< std::shared_ptr< full_block_type > > branch{ first };
      const uint32_t first_slot = 2 + 5 * b;
      for( uint32_t i = 0; i < registered.size(); ++i )
        branch.push_back( block_on( branch.back(), registered[ i ], first_slot + i ) );
      branch.push_back( block_on( branch.back(), top_voted[ 12 + 2 * b ], first_slot + 3 ) );
      branch.push_back( block_on( branch.back(), top_voted[ 13 + 2 * b ], first_slot + 4 ) );
      for( size_t i = 1; i < branch.size(); ++i )
      {
        existing_block_flow_control block_ctrl( branch[ i ] );
        BOOST_CHECK_THROW( get_chain_plugin().push_block( block_ctrl ), unlinkable_block_exception );
        BOOST_REQUIRE( get_chain_plugin().is_unchecked_block( branch[ i ]->get_block_id() ) );
      }
      branches.push_back( std::move( branch ) );
    }
    BOOST_CHECK_EQUAL( push_fork_block( *this, first ), fork_block_outcome::checked );

    const auto checked = [&]( const std::vector< std::shared_ptr< full_block_type > >& blocks )
    {
      return static_cast< uint32_t >( std::count_if( blocks.begin(), blocks.end(), [&]( const std::shared_ptr< full_block_type >& block )
      {
        return get_block_reader().is_known_block( block->get_block_id() ) &&
               !get_chain_plugin().is_unchecked_block( block->get_block_id() );
      } ) );
    };
    for( size_t i = 1; i <= registered.size(); ++i )
      BOOST_TEST_CONTEXT( "height #" << branches[ 0 ][ i ]->get_block_num() )
        BOOST_CHECK_LE( checked( { branches[ 0 ][ i ], branches[ 1 ][ i ] } ), MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT );
    const size_t fifth = registered.size() + 1;
    BOOST_REQUIRE_EQUAL( branches[ 0 ][ fifth ]->get_block_num(), at_fifth_height.front()->get_block_num() );
    std::vector< std::shared_ptr< full_block_type > > of_top_voted = at_fifth_height;
    of_top_voted.push_back( branches[ 0 ][ fifth ] );
    of_top_voted.push_back( branches[ 1 ][ fifth ] );
    BOOST_CHECK_EQUAL( checked( of_top_voted ), MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT );
    BOOST_CHECK( checked( branches[ 0 ] ) == branches[ 0 ].size() || checked( branches[ 1 ] ) == branches[ 1 ].size() );
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /**
   * On the chain of @p fixture, which registers three witnesses outside the top voted ones (registered), a fork point
   * at the last block but one of a schedule group above the last irreversible block, the chain going on from it by ten
   * of the top voted witnesses past the first group after the two the schedules at the fork point tell exactly, and a
   * branch leaving it there through those two groups, each block checked, ending at the last block of a group
   * (exact_tip)
   */
  struct past_exact_groups
  {
    explicit past_exact_groups( hived_fixture& fixture ) : _fixture( fixture )
    {
      database& db = *fixture.db;
      fixture.generate_blocks( 63 );
      for( uint32_t i = 1; i <= 3; ++i )
      {
        const std::string name = "witness0" + std::to_string( i );
        fixture.account_create( name, fixture.init_account_pub_key );
        fixture.witness_create( name, fixture.init_account_priv_key, "url", fixture.init_account_pub_key, HIVE_asset( 0 ) );
        registered.push_back( name );
      }
      fixture.generate_block();
      while( db.head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
        fixture.generate_block();
      const auto fork_point = fixture.get_block_reader().head_block();
      const uint32_t fork_point_num = fork_point->get_block_num();
      const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
      const std::set< account_name_type > top_voted_set = top_voted_witnesses( db );
      top_voted.assign( top_voted_set.begin(), top_voted_set.end() );
      BOOST_REQUIRE_EQUAL( top_voted.size(), FORK_BLOCK_TOP_VOTED_WITNESSES );
      for( const account_name_type& witness : registered )
        BOOST_REQUIRE( top_voted_set.count( witness ) == 0 );
      split_side chain( fixture, std::set< account_name_type >( top_voted.begin(), top_voted.begin() + 10 ),
                        fixture.init_account_priv_key );
      for( uint32_t slot = 1; db.head_block_num() < first_unscheduled + HIVE_MAX_WITNESSES; ++slot )
        chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
      BOOST_REQUIRE_LT( db.get_last_irreversible_block_num(), fork_point_num );
      head = db.head_block_id();

      // a slot later than the chain's first block
      timestamp = fixture.get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
      exact_tip = fork_point;
      for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
      {
        timestamp += HIVE_BLOCK_INTERVAL;
        exact_tip = block_by( exact_tip->get_block_id(), witness_scheduled_by_fork_point( db, timestamp, fork_point_num, num ),
                              timestamp, fixture.init_account_priv_key );
        BOOST_REQUIRE_EQUAL( push_fork_block( fixture, exact_tip ), fork_block_outcome::checked );
      }
      BOOST_REQUIRE_EQUAL( exact_tip->get_block_num() % HIVE_MAX_WITNESSES, 0u );
    }

    /// A block on @p parent by @p witness, @p slots_later slots after the time of exact_tip, signed with the init key
    std::shared_ptr< full_block_type > block_on( const std::shared_ptr< full_block_type >& parent,
                                                 const account_name_type& witness, uint32_t slots_later ) const
    {
      return block_by( parent->get_block_id(), witness, timestamp + slots_later * HIVE_BLOCK_INTERVAL,
                       _fixture.init_account_priv_key );
    }

    /// Whether @p block is stored and checked
    bool is_checked( const std::shared_ptr< full_block_type >& block ) const
    {
      return _fixture.get_block_reader().is_known_block( block->get_block_id() ) &&
             !_fixture.get_chain_plugin().is_unchecked_block( block->get_block_id() );
    }

    std::vector< account_name_type >   registered;
    /// the top voted witnesses at the fork point, by name
    std::vector< account_name_type >   top_voted;
    std::shared_ptr< full_block_type > exact_tip;
    fc::time_point_sec                 timestamp;
    /// the head of the chain, which the blocks of the branch don't change
    block_id_type                      head;

  private:
    hived_fixture& _fixture;
  };
}

/// Past the exactly checked schedule groups, on a block of a top voted witness, a block of a witness outside the top
/// voted ones takes the one place at its height for such blocks, and a block of another such witness there is held.
/// MAX_UNCHECKED_BLOCKS_PER_HEIGHT blocks at that height signed with keys no witness has, kept unchecked after it, take
/// the places of each other, not the held block's: it stays, and once a block of a top voted witness builds on it, it
/// takes the place of the first one, which no such block builds on.
BOOST_FIXTURE_TEST_CASE( held_fork_block_stays_until_backed, clean_database_fixture )
{
  try {
    past_exact_groups branch( *this );
    const auto& top_voted = branch.top_voted;
    const auto base = branch.block_on( branch.exact_tip, top_voted[ 0 ], 1 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, base ), fork_block_outcome::checked );
    const auto taken = branch.block_on( base, branch.registered[ 0 ], 2 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, taken ), fork_block_outcome::checked );
    const auto held = branch.block_on( base, branch.registered[ 1 ], 3 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, held ), fork_block_outcome::unchecked );

    for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      const auto keyless = with_foreign_signature( branch.block_on( base, top_voted[ 1 + i ], 4 + i ) );
      BOOST_CHECK_EQUAL( push_fork_block( *this, keyless ), fork_block_outcome::unchecked );
    }
    BOOST_REQUIRE( get_block_reader().is_known_block( held->get_block_id() ) );

    BOOST_CHECK_EQUAL( push_fork_block( *this, branch.block_on( held, top_voted[ 9 ], 4 + fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT ) ),
                       fork_block_outcome::checked );
    BOOST_CHECK( branch.is_checked( held ) );
    BOOST_CHECK( !branch.is_checked( taken ) );
    BOOST_CHECK( db->head_block_id() == branch.head );
  }
  FC_LOG_AND_RETHROW()
}

/// Past the exactly checked schedule groups, at a height where a block of a witness outside the top voted ones takes
/// the one place for such blocks, a block of another such witness is held; on it a block of a top voted witness is held
/// too, MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT blocks of top voted witnesses of another branch at its height. Once a checked
/// block of a top voted witness builds on that held block, the first held block is backed through it, and takes the
/// place of the block no such block builds on; the held block above it stays held.
BOOST_FIXTURE_TEST_CASE( fork_block_backed_through_held_block_of_top_voted_witness, clean_database_fixture )
{
  try {
    past_exact_groups branch( *this );
    const auto& top_voted = branch.top_voted;
    const auto base = branch.block_on( branch.exact_tip, top_voted[ 0 ], 1 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, base ), fork_block_outcome::checked );
    const auto sibling = branch.block_on( base, top_voted[ 1 ], 2 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, sibling ), fork_block_outcome::checked );
    const auto taken = branch.block_on( base, branch.registered[ 0 ], 3 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, taken ), fork_block_outcome::checked );
    const auto held = branch.block_on( base, branch.registered[ 1 ], 4 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, held ), fork_block_outcome::unchecked );
    for( uint32_t i = 0; i < MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT; ++i )
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, branch.block_on( sibling, top_voted[ 2 + i ], 5 + i ) ),
                           fork_block_outcome::checked );
    const uint32_t next_slot = 5 + MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT;
    const auto held_of_top_voted = branch.block_on( held, top_voted[ 2 + MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT ], next_slot );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, held_of_top_voted ), fork_block_outcome::unchecked );
    BOOST_CHECK( !branch.is_checked( held ) );

    BOOST_CHECK_EQUAL( push_fork_block( *this, branch.block_on( held_of_top_voted, top_voted[ 3 + MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT ],
                                                                next_slot + 1 ) ),
                       fork_block_outcome::checked );
    BOOST_CHECK( branch.is_checked( held ) );
    BOOST_CHECK( !branch.is_checked( taken ) );
    BOOST_CHECK( !branch.is_checked( held_of_top_voted ) );
    BOOST_CHECK( db->head_block_id() == branch.head );
  }
  FC_LOG_AND_RETHROW()
}

/// Past the exactly checked schedule groups, at a height where a block of a witness outside the top voted ones takes
/// the one place for such blocks, a block of another such witness is held. A block of a top voted witness on each backs
/// both as deep: the first keeps its place. Once a second one builds on the block on the held one, that one is backed
/// deeper, and takes the place of the first.
BOOST_FIXTURE_TEST_CASE( deeper_backed_fork_block_takes_place_of_one_backed_less_deep, clean_database_fixture )
{
  try {
    past_exact_groups branch( *this );
    const auto& top_voted = branch.top_voted;
    const auto base = branch.block_on( branch.exact_tip, top_voted[ 0 ], 1 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, base ), fork_block_outcome::checked );
    const auto taken = branch.block_on( base, branch.registered[ 0 ], 2 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, taken ), fork_block_outcome::checked );
    const auto held = branch.block_on( base, branch.registered[ 1 ], 3 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, held ), fork_block_outcome::unchecked );

    BOOST_REQUIRE_EQUAL( push_fork_block( *this, branch.block_on( taken, top_voted[ 1 ], 4 ) ), fork_block_outcome::checked );
    const auto on_held = branch.block_on( held, top_voted[ 2 ], 5 );
    BOOST_REQUIRE_EQUAL( push_fork_block( *this, on_held ), fork_block_outcome::checked );
    BOOST_CHECK( branch.is_checked( taken ) );
    BOOST_CHECK( !branch.is_checked( held ) );

    BOOST_CHECK_EQUAL( push_fork_block( *this, branch.block_on( on_held, top_voted[ 3 ], 6 ) ), fork_block_outcome::checked );
    BOOST_CHECK( branch.is_checked( held ) );
    BOOST_CHECK( !branch.is_checked( taken ) );
    BOOST_CHECK( db->head_block_id() == branch.head );
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  using fork_verdict = fork_block_check_result::verdict;

  /**
   * A branch leaving the chain of a fixture at its block fork_point_num, whose blocks a fork_block_checker the test
   * owns checks as they are added, as the block writer would before storing them; they are not pushed to the chain.
   * Each block is in the next slot after its parent's (the first a slot later, so it differs from the chain's), by the
   * witness the schedules at the fork point name for it unless named, signed with the init key unless named
   */
  class checked_branch
  {
  public:
    checked_branch( hived_fixture& fixture, fork_block_checker& checker, uint32_t fork_point_num )
      : _db( *fixture.db ), _checker( checker ), _key( fixture.init_account_priv_key ), _fork_point_num( fork_point_num ),
        _state_head( std::make_shared< fork_item >( fixture.get_block_reader().head_block() ) )
    {
      _items.push_back( std::make_shared< fork_item >( fixture.get_block_reader().get_block_by_number( fork_point_num ) ) );
    }

    /// Checks the next block, carrying @p transactions, and makes it the tip
    fork_block_check_result add( const std::vector< full_transaction_ptr >& transactions )
    {
      return add_by( next_witness(), _key, transactions );
    }

    /// Checks the next block, by @p witness, signed with @p key, carrying @p transactions, and makes it the tip
    fork_block_check_result add_by( const account_name_type& witness, const fc::ecc::private_key& key,
                                    const std::vector< full_transaction_ptr >& transactions = {} )
    {
      const item_ptr& parent = _items.back();
      const auto block = block_by( parent->get_block_id(), witness, next_time( 1 ), key, transactions );
      // none stored
      const fork_block_check_result result = _checker.check( _db, *block, parent, _state_head,
                                                             []( uint32_t ) { return std::vector< item_ptr >(); } );
      auto item = std::make_shared< fork_item >( block );
      item->prev = parent;
      _items.push_back( std::move( item ) );
      return result;
    }

    uint32_t tip_num() const { return _items.back()->get_block_num(); }
    const fc::time_point_sec tip_time() const { return _items.back()->get_block_header().timestamp; }
    /// The witness the schedules at the fork point name for the @p later -th block after the tip
    account_name_type next_witness( uint32_t later = 1 ) const { return witness_of( next_time( later ), tip_num() + later ); }

  private:
    /// The time of the @p later -th block after the tip
    fc::time_point_sec next_time( uint32_t later ) const
    {
      return tip_time() + ( ( _items.size() == 1 ? 1 : 0 ) + later ) * HIVE_BLOCK_INTERVAL;
    }

    /// The witness the schedules at the fork point name for the slot of @p timestamp of block @p block_num: past the
    /// exactly checked groups, the positions of the last of them
    account_name_type witness_of( fc::time_point_sec timestamp, uint32_t block_num ) const
    {
      const uint32_t last_exact = ( _fork_point_num / HIVE_MAX_WITNESSES + 2 ) * HIVE_MAX_WITNESSES;
      return witness_scheduled_by_fork_point( _db, timestamp, _fork_point_num, std::min( block_num, last_exact ) );
    }

    const database&         _db;
    fork_block_checker&     _checker;
    fc::ecc::private_key    _key;
    uint32_t                _fork_point_num;
    item_ptr                _state_head;
    /// the fork point, then the branch's blocks: the blocks hold their parents by weak links only
    std::vector< item_ptr > _items;
  };

  /// @p count unsigned transactions of one operation each that sets the owner authority of an account named after
  /// @p prefix and the transaction's number, with the TaPoS of @p reference, expiring at @p expiration
  std::vector< full_transaction_ptr > unsigned_authority_changes( uint32_t count, const std::string& prefix,
    const block_id_type& reference, fc::time_point_sec expiration )
  {
    const auto pack = serialization_mode_controller::get_current_pack();
    std::vector< full_transaction_ptr > transactions;
    for( uint32_t i = 0; i < count; ++i )
    {
      account_update_operation update;
      update.account = prefix + std::to_string( i );
      update.owner = authority( 1, account_name_type( HIVE_INIT_MINER_NAME ), 1 );
      signed_transaction trx;
      trx.operations.push_back( update );
      trx.set_reference_block( reference );
      trx.set_expiration( expiration );
      transactions.push_back( full_transaction_type::create_from_signed_transaction( trx, pack, false ) );
    }
    return transactions;
  }

  /// Requires @p checked to be kept unchecked for a reason that names @p words
  void require_unchecked_for( const fork_block_check_result& checked, const std::string& words )
  {
    BOOST_CHECK_MESSAGE( checked.result == fork_verdict::unchecked && checked.reason.find( words ) != std::string::npos,
                         "verdict " << static_cast< int >( checked.result ) << ": " << checked.reason );
  }

  /// Requires @p checked to be neither refused nor unswitchable
  void require_stored( const fork_block_check_result& checked )
  {
    BOOST_CHECK_MESSAGE( checked.result == fork_verdict::passed || checked.result == fork_verdict::unchecked,
                         "verdict " << static_cast< int >( checked.result ) << ": " << checked.reason );
  }

  /// Requires @p checked to be stored, and kept unchecked, if at all, for no rule of the producer's signing key (the
  /// share of the top voted witnesses of a group may keep a block of a branch past its exact groups unchecked)
  void require_signed_with_key_in_force( const fork_block_check_result& checked )
  {
    require_stored( checked );
    BOOST_CHECK_MESSAGE( checked.reason.find( "the key witness" ) == std::string::npos &&
                         checked.reason.find( "signing key of witness" ) == std::string::npos,
                         "verdict " << static_cast< int >( checked.result ) << ": " << checked.reason );
  }

  /// A transaction of a witness_update_operation that sets the signing key of @p witness to @p key, signed with
  /// @p signer, with the TaPoS of @p reference, expiring at @p expiration
  full_transaction_ptr signing_key_change( const database& db, const account_name_type& witness, const fc::ecc::private_key& key,
    const fc::ecc::private_key& signer, const block_id_type& reference, fc::time_point_sec expiration )
  {
    witness_update_operation update;
    update.owner = witness;
    update.url = "url";
    update.block_signing_key = key.get_public_key();
    update.fee = asset( 0, HIVE_SYMBOL );
    signed_transaction trx;
    trx.operations.push_back( update );
    trx.set_reference_block( reference );
    trx.set_expiration( expiration );
    const auto pack = serialization_mode_controller::get_current_pack();
    full_transaction_ptr transaction = full_transaction_type::create_from_signed_transaction( trx, pack, false );
    transaction->sign_transaction( std::vector< fc::ecc::private_key >{ signer }, db.get_chain_id(), pack );
    return transaction;
  }
}

/// A block of another branch carrying thousands of unsigned transactions that set owner authorities, larger than the
/// maximum block size in force for it, is kept unchecked, but a block built on it passes. A block of one such operation
/// more than FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK, carrying a signing key change as well, passes, and so does a block
/// built on it by that witness signed with the new key: the key changes of a block past the bound are read, the
/// authorities its other operations may set taken as changed. Past the first reshuffle, such a block larger than the
/// maximum block size at the fork point is not kept unchecked for its size. Along a branch of 128 blocks of
/// FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK such operations each, every block is summarized once and the bytes the kept
/// summaries take stay within a bound of 2 MiB; past FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BRANCH such operations, a key
/// change is still read: a block signed with the new key is not kept unchecked for its key. None is refused.
BOOST_FIXTURE_TEST_CASE( fork_blocks_of_many_authority_changes_bounded, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const uint32_t fork_point_num = db->head_block_num() - 1;
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type fork_point_id = get_block_reader().get_block_by_number( fork_point_num )->get_block_id();
    const fc::time_point_sec expiration = db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2;
    const auto authority_changes = [&]( uint32_t count, const std::string& prefix )
    {
      return unsigned_authority_changes( count, prefix, fork_point_id, expiration );
    };
    const fc::ecc::private_key new_key = generate_private_key( "new signing key" );
    // the key of the witness of the block after the next one changed to new_key
    const auto key_change_for_block_after_next = [&]( const checked_branch& branch )
    {
      return signing_key_change( *db, branch.next_witness( 2 ), new_key, init_account_priv_key, fork_point_id, expiration );
    };

    BOOST_TEST_CONTEXT( "thousands of transactions" )
    {
      fork_block_checker checker;
      checked_branch branch( *this, checker, fork_point_num );
      const auto transactions = authority_changes( 3000, "ja" );
      BOOST_REQUIRE_GT( full_block_type::create_from_block_header_and_transactions( block_header(), transactions, nullptr )
                          ->get_uncompressed_block_size(), db->get_dynamic_global_properties().get_maximum_block_size() );
      require_unchecked_for( branch.add( transactions ), "maximum block size" );
      BOOST_CHECK( branch.add( {} ).result == fork_verdict::passed );
      BOOST_CHECK_EQUAL( checker.get_stats().summarized_blocks, 1u );
    }
    BOOST_TEST_CONTEXT( "one operation too many, with a key change" )
    {
      fork_block_checker checker;
      checked_branch branch( *this, checker, fork_point_num );
      std::vector< full_transaction_ptr > transactions = authority_changes( FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK, "jb" );
      transactions.push_back( key_change_for_block_after_next( branch ) );
      BOOST_CHECK( branch.add( transactions ).result == fork_verdict::passed );
      const account_name_type witness = branch.next_witness();
      const fork_block_check_result signed_with_new_key = branch.add_by( witness, new_key );
      BOOST_CHECK_MESSAGE( signed_with_new_key.result == fork_verdict::passed, signed_with_new_key.reason );
    }
    BOOST_TEST_CONTEXT( "larger than the maximum block size at the fork point, past the first reshuffle" )
    {
      fork_block_checker checker;
      checked_branch branch( *this, checker, fork_point_num );
      while( branch.tip_num() <= ( fork_point_num / HIVE_MAX_WITNESSES + 1 ) * HIVE_MAX_WITNESSES )
        require_stored( branch.add( {} ) );
      const fork_block_check_result large = branch.add( authority_changes( 3000, "jd" ) );
      require_stored( large );
      BOOST_CHECK_MESSAGE( large.reason.find( "maximum block size" ) == std::string::npos, large.reason );
    }
    BOOST_TEST_CONTEXT( "a branch of 128 blocks" )
    {
      const size_t bound = 2 * 1024 * 1024;
      fork_block_checker checker( bound );
      checked_branch branch( *this, checker, fork_point_num );
      for( uint32_t i = 0; i < 128; ++i )
      {
        require_stored( branch.add( authority_changes( FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK, "jc" + std::to_string( i ) + "x" ) ) );
        BOOST_CHECK_LE( checker.cached_bytes(), bound );
      }
      BOOST_CHECK_EQUAL( checker.get_stats().summarized_blocks, 127u );
      BOOST_REQUIRE_LT( FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BRANCH, 127 * FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK );
      require_signed_with_key_in_force( branch.add( { key_change_for_block_after_next( branch ) } ) );
      const account_name_type witness = branch.next_witness();
      require_signed_with_key_in_force( branch.add_by( witness, new_key ) );
    }
  }
  FC_LOG_AND_RETHROW()
}

/// A branch past its exactly checked schedule groups, all of its blocks by witnesses among the 20 with the most votes:
/// a group's first block is stored as checked; the next one, in a slot at the same position a round later by another
/// witness, is kept unchecked for the group's order; a third one, at the next position by a third witness, fits the
/// order of both and is stored as checked, while the second stays unchecked: its order doesn't fit the first's.
BOOST_FIXTURE_TEST_CASE( fork_block_breaking_group_order_not_promoted, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    while( db->head_block_num() % HIVE_MAX_WITNESSES != HIVE_MAX_WITNESSES - 2 )
      generate_block();
    const auto fork_point = get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    const uint32_t first_unscheduled = fork_point_num + 2 + HIVE_MAX_WITNESSES + 1;
    BOOST_REQUIRE_EQUAL( first_unscheduled % HIVE_MAX_WITNESSES, 1u );
    std::vector< account_name_type > top_voted;
    for( const witness_object& witness : db->get_index< witness_index, by_vote_name >() )
      if( top_voted.size() < HIVE_MAX_VOTED_WITNESSES_HF17 && !witness.is_disabled() )
        top_voted.push_back( witness.owner );
    // the chain goes on longer than the branch, with too few witnesses to make the fork point irreversible
    split_side chain( *this, std::set< account_name_type >( top_voted.begin(), top_voted.begin() + 10 ), init_account_priv_key );
    for( uint32_t slot = 1; db->head_block_num() < first_unscheduled + 10; ++slot )
      chain.produce_at( fork_point->get_block_header().timestamp + slot * HIVE_BLOCK_INTERVAL );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const block_id_type head = db->head_block_id();

    // the exactly checked groups, a slot later than the chain's first block
    fc::time_point_sec timestamp = get_block_reader().get_block_by_number( fork_point_num + 1 )->get_block_header().timestamp;
    std::shared_ptr< full_block_type > tip = fork_point;
    for( uint32_t num = fork_point_num + 1; num < first_unscheduled; ++num )
    {
      timestamp += HIVE_BLOCK_INTERVAL;
      tip = block_by( tip->get_block_id(), witness_scheduled_by_fork_point( *db, timestamp, fork_point_num, num ), timestamp,
                      init_account_priv_key );
      BOOST_REQUIRE_EQUAL( push_fork_block( *this, tip ), fork_block_outcome::checked );
    }

    const auto first = block_by( tip->get_block_id(), top_voted[ 0 ], timestamp + HIVE_BLOCK_INTERVAL, init_account_priv_key );
    BOOST_CHECK_EQUAL( push_fork_block( *this, first ), fork_block_outcome::checked );
    const fc::time_point_sec round_later = first->get_block_header().timestamp + HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL;
    const auto same_position = block_by( first->get_block_id(), top_voted[ 1 ], round_later, init_account_priv_key );
    BOOST_CHECK_EQUAL( push_fork_block( *this, same_position ), fork_block_outcome::unchecked );
    const auto next_position = block_by( same_position->get_block_id(), top_voted[ 2 ], round_later + HIVE_BLOCK_INTERVAL,
                                         init_account_priv_key );
    BOOST_CHECK_EQUAL( push_fork_block( *this, next_position ), fork_block_outcome::checked );
    BOOST_CHECK( get_chain_plugin().is_unchecked_block( same_position->get_block_id() ) );
    BOOST_CHECK( !get_chain_plugin().is_unchecked_block( first->get_block_id() ) );
    BOOST_CHECK( db->head_block_id() == head );
  }
  FC_LOG_AND_RETHROW()
}

/// Accounts whose active authorities are another account's, two deep: a witness_update_operation of a branch for the
/// top one, signed with a key the bottom one's active authority was set to earlier on the branch, is not followed, as
/// the change two accounts down is not. A block of that account past the exactly checked groups, where the group's
/// blocks before it are of the top voted witnesses, is kept unchecked, not refused, as an operation of the branch named
/// it; a block of another account no operation of the branch names is refused for its producer.
BOOST_FIXTURE_TEST_CASE( fork_block_of_witness_made_on_branch_under_nested_authority_kept_unchecked, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const fc::ecc::private_key bottom_key = generate_private_key( "bottom" );
    account_create( "bottom", bottom_key.get_public_key() );
    account_create( "middle", bottom_key.get_public_key() );
    account_create( "top", bottom_key.get_public_key() );
    account_create( "other", bottom_key.get_public_key() );
    account_update2( "middle", {}, authority( 1, account_name_type( "bottom" ), 1 ), {}, {}, "", "", bottom_key );
    account_update2( "top", {}, authority( 1, account_name_type( "middle" ), 1 ), {}, {}, "", "", bottom_key );
    generate_blocks( 2 );
    const uint32_t fork_point_num = db->head_block_num() - 1;
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    BOOST_REQUIRE( db->find_witness( "top" ) == nullptr );
    const block_id_type fork_point_id = get_block_reader().get_block_by_number( fork_point_num )->get_block_id();
    const fc::time_point_sec expiration = db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2;
    const fc::ecc::private_key branch_key = generate_private_key( "set on the branch" );

    fork_block_checker checker;
    checked_branch branch( *this, checker, fork_point_num );
    account_update2_operation update;
    update.account = "bottom";
    update.active = authority( 1, public_key_type( branch_key.get_public_key() ), 1 );
    const auto pack = serialization_mode_controller::get_current_pack();
    signed_transaction trx;
    trx.operations.push_back( update );
    trx.set_reference_block( fork_point_id );
    trx.set_expiration( expiration );
    full_transaction_ptr bottom_change = full_transaction_type::create_from_signed_transaction( trx, pack, false );
    bottom_change->sign_transaction( std::vector< fc::ecc::private_key >{ bottom_key }, db->get_chain_id(), pack );
    BOOST_CHECK( branch.add( { bottom_change } ).result == fork_verdict::passed );
    BOOST_CHECK( branch.add( { signing_key_change( *db, "top", init_account_priv_key, branch_key, fork_point_id, expiration ) } )
                   .result == fork_verdict::passed );
    // past the exact groups, three blocks into a group: at least two of them of top voted witnesses (one of the 21
    // scheduled is not one), so the group's share lets a block of another witness pass
    const uint32_t first_unscheduled = ( fork_point_num / HIVE_MAX_WITNESSES + 2 ) * HIVE_MAX_WITNESSES + 1;
    while( branch.tip_num() < first_unscheduled + 2 )
      require_stored( branch.add( {} ) );
    const fork_block_check_result made_on_branch = branch.add_by( "top", init_account_priv_key );
    require_unchecked_for( made_on_branch, "names it" );
    const fork_block_check_result named_by_none = branch.add_by( "other", init_account_priv_key );
    BOOST_CHECK_MESSAGE( named_by_none.result == fork_verdict::violates, named_by_none.reason );
  }
  FC_LOG_AND_RETHROW()
}

/// Two branches leaving the chain one block apart, past their exactly checked schedule groups, checked in turn by one
/// fork_block_checker: the top voted witnesses at each fork point are computed once.
BOOST_FIXTURE_TEST_CASE( top_voted_witnesses_computed_once_per_fork_point, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const uint32_t head_num = db->head_block_num();
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), head_num - 2 );
    fork_block_checker checker;
    checked_branch first( *this, checker, head_num - 2 );
    checked_branch second( *this, checker, head_num - 1 );
    // past the exactly checked groups of both
    const uint32_t past_exact_groups = ( ( head_num - 1 ) / HIVE_MAX_WITNESSES + 3 ) * HIVE_MAX_WITNESSES + 10;
    while( first.tip_num() < past_exact_groups )
      require_stored( first.add( {} ) );
    while( second.tip_num() < past_exact_groups )
      require_stored( second.add( {} ) );
    BOOST_REQUIRE_EQUAL( checker.get_stats().top_voted_computations, 2u );
    for( uint32_t i = 0; i < 10; ++i )
    {
      require_stored( first.add( {} ) );
      require_stored( second.add( {} ) );
    }
    BOOST_CHECK_EQUAL( checker.get_stats().top_voted_computations, 2u );
  }
  FC_LOG_AND_RETHROW()
}

/// Transactions the chain applied in the block where a branch leaves it expire after it, so the undo states keep them
/// as removed. Blocks of the branch carrying changes of signing keys are checked against the transactions the state
/// at the fork point knew: the undo states are read once for the removed transactions, which are looked up by id, not
/// read again for each transaction or block checked.
BOOST_FIXTURE_TEST_CASE( removed_transactions_read_once_for_fork_blocks, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const uint32_t expiring = 30;
    std::vector< transaction_id_type > expired;
    for( uint32_t i = 0; i < expiring; ++i )
    {
      transfer_operation transfer;
      transfer.from = HIVE_INIT_MINER_NAME;
      transfer.to = HIVE_INIT_MINER_NAME "1";
      transfer.amount = ASSET( "0.001 TESTS" );
      transfer.memo = std::to_string( i );
      signed_transaction trx;
      trx.operations.push_back( transfer );
      trx.set_expiration( db->head_block_time() + 2 * HIVE_BLOCK_INTERVAL );
      expired.push_back( push_transaction( trx, init_account_priv_key )->get_transaction_id() );
    }
    generate_block();
    const uint32_t fork_point_num = db->head_block_num();
    const block_id_type fork_point_id = db->head_block_id();
    generate_blocks( 4 );
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    for( const transaction_id_type& id : expired )
      BOOST_REQUIRE( ( db->find< transaction_object, by_trx_id >( id ) == nullptr ) );

    const auto pack = serialization_mode_controller::get_current_pack();
    const std::vector< account_name_type > witnesses = witness_names( *db );
    fork_block_checker checker;
    checked_branch branch( *this, checker, fork_point_num );
    for( uint32_t block = 0; block < 3; ++block )
    {
      std::vector< full_transaction_ptr > transactions;
      for( uint32_t i = 0; i < 10; ++i )
      {
        witness_update_operation update;
        update.owner = witnesses[ i ];
        update.url = "url " + std::to_string( block );
        update.block_signing_key = init_account_pub_key;
        update.fee = asset( 0, HIVE_SYMBOL );
        signed_transaction trx;
        trx.operations.push_back( update );
        trx.set_reference_block( fork_point_id );
        trx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
        transactions.push_back( full_transaction_type::create_from_signed_transaction( trx, pack, false ) );
        transactions.back()->sign_transaction( std::vector< fc::ecc::private_key >{ init_account_priv_key }, db->get_chain_id(), pack );
      }
      BOOST_CHECK( branch.add( transactions ).result == fork_verdict::passed );
    }
    require_stored( branch.add( {} ) );
    BOOST_CHECK_EQUAL( checker.get_stats().summarized_blocks, 3u );
    BOOST_CHECK_EQUAL( checker.get_stats().removed_transactions_read, uint64_t( expiring ) );
  }
  FC_LOG_AND_RETHROW()
}

/// With room for a few dozen summaries, a branch of 200 blocks is checked block by block, each block summarized once:
/// the summary of a block's parent, used last, is kept while those used least recently are forgotten.
BOOST_FIXTURE_TEST_CASE( long_fork_branch_summarized_once_per_block, clean_database_fixture )
{
  try {
    generate_blocks( 63 );
    const uint32_t fork_point_num = db->head_block_num() - 1;
    BOOST_REQUIRE_LT( db->get_last_irreversible_block_num(), fork_point_num );
    const size_t bound = 16 * 1024;
    fork_block_checker checker( bound );
    checked_branch branch( *this, checker, fork_point_num );
    size_t most_bytes = 0;
    for( uint32_t i = 0; i < 200; ++i )
    {
      require_stored( branch.add( {} ) );
      BOOST_CHECK_LE( checker.cached_bytes(), bound );
      most_bytes = std::max( most_bytes, checker.cached_bytes() );
    }
    // summaries were forgotten
    BOOST_REQUIRE_GT( most_bytes * 2, bound );
    BOOST_CHECK_EQUAL( checker.get_stats().summarized_blocks, 199u );
  }
  FC_LOG_AND_RETHROW()
}

/// A network splits where hardfork 28 is not in force. The active authorities of the witness accounts are keys other
/// than their owner key. On this node's side the hardfork activates, which makes an active authority strict: no longer
/// met by the owner authority. The other side changes the signing key of a witness by a witness_update_operation signed
/// with the owner key of its account, valid there. A block of that side signed with the new key is stored as checked,
/// as the authority is checked under the hardforks in force where the branch leaves the chain.
BOOST_AUTO_TEST_CASE( fork_block_key_change_checked_under_fork_point_hardforks )
{
  try {
    hardfork_database_fixture fixture( database_fixture::shared_file_size_big, HIVE_HARDFORK_1_27 );
    database& db = *fixture.db;
    fixture.generate_blocks( 63 );
    // the branch's first two blocks of one schedule
    while( ( db.head_block_num() + 1 ) % HIVE_MAX_WITNESSES > HIVE_MAX_WITNESSES / 2 )
      fixture.generate_block();
    const fc::ecc::private_key active_key = fixture.generate_private_key( "active key" );
    const std::vector< account_name_type > witnesses = witness_names( db );
    for( const account_name_type& witness : witnesses )
      fixture.account_update2( witness, {}, authority( 1, public_key_type( active_key.get_public_key() ), 1 ), {}, {}, "", "",
                               fixture.init_account_priv_key );
    fixture.generate_block();
    const auto fork_point = fixture.get_block_reader().head_block();
    const uint32_t fork_point_num = fork_point->get_block_num();
    BOOST_REQUIRE( !db.has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ) );
    // due now, so the next block applies it, as any hardfork is applied
    db.set_hardfork( HIVE_HARDFORK_1_28, false );
    fixture.generate_blocks( 3 );
    BOOST_REQUIRE( db.has_hardfork( HIVE_HARDFORK_1_28_ALLOW_STRICT_AND_MIXED_AUTHORITIES ) );
    BOOST_REQUIRE_LT( db.get_last_irreversible_block_num(), fork_point_num );

    const fc::time_point_sec first_time = fork_point->get_block_header().timestamp + HIVE_BLOCK_INTERVAL;
    const fc::time_point_sec second_time = first_time + HIVE_BLOCK_INTERVAL;
    const account_name_type first_witness = witness_scheduled_by_fork_point( db, first_time, fork_point_num, fork_point_num + 1 );
    const account_name_type changing = witness_scheduled_by_fork_point( db, second_time, fork_point_num, fork_point_num + 2 );
    BOOST_REQUIRE( first_witness != changing );
    const fc::ecc::private_key new_key = fixture.generate_private_key( "new signing key" );
    witness_update_operation update;
    update.owner = changing;
    update.url = "url";
    update.block_signing_key = new_key.get_public_key();
    update.fee = asset( 0, HIVE_SYMBOL );
    signed_transaction trx;
    trx.operations.push_back( update );
    trx.set_reference_block( fork_point->get_block_id() );
    trx.set_expiration( first_time + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
    const auto pack = serialization_mode_controller::get_current_pack();
    full_transaction_ptr change = full_transaction_type::create_from_signed_transaction( trx, pack, false );
    // the owner key, not the active one
    change->sign_transaction( std::vector< fc::ecc::private_key >{ fixture.init_account_priv_key }, db.get_chain_id(), pack );

    const auto carrier = block_by( fork_point->get_block_id(), first_witness, first_time, fixture.init_account_priv_key, { change } );
    BOOST_CHECK_EQUAL( push_fork_block( fixture, carrier ), fork_block_outcome::checked );
    BOOST_CHECK_EQUAL( push_fork_block( fixture, block_by( carrier->get_block_id(), changing, second_time, new_key ) ),
                       fork_block_outcome::checked );
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /// A clean database whose schedules hold four witnesses: the init miner and three more
  struct four_witnesses_fixture : public hived_fixture
  {
    four_witnesses_fixture()
    {
      configuration_data.set_initial_asset_supply( HIVE_INITIAL_TEST_SUPPLY, HBD_INITIAL_TEST_SUPPLY, HP_INITIAL_TEST_SUPPLY );
      configuration_data.set_init_witnesses( { HIVE_INIT_MINER_NAME "1", HIVE_INIT_MINER_NAME "2", HIVE_INIT_MINER_NAME "3" } );
      postponed_init( { config_line_t( { "shared-file-size", { std::to_string( 1024 * 1024 * shared_file_size_big ) } } ) } );
      init_account_pub_key = init_account_priv_key.get_public_key();
      // as clean_database_fixture does
      generate_block();
      db->set_hardfork( HIVE_BLOCKCHAIN_VERSION.minor_v() );
      generate_block();
    }

    virtual ~four_witnesses_fixture() { configuration_data.set_init_witnesses( {} ); }
  };
}

/// With four witnesses, schedules of four: a network splits for ten minutes, one witness on one side and three on the
/// other. A block on the fork point in the slot of the longer side's first block by another witness is refused for its
/// producer. A node of the shorter side gets the longer side's chain as sync delivers it: it refuses none and keeps
/// none unchecked, the positions in its schedule groups past the exact ones taken modulo four, switches to that chain
/// once it is longer, and ends at its head.
BOOST_AUTO_TEST_CASE( split_with_schedule_of_four_heals )
{
  try
  {
    four_witnesses_fixture fixture1;
    database& db1 = *fixture1.db;
    auto common_logging_config = fixture1.get_logging_config();
    const auto init_key = fixture1.init_account_priv_key;
    fixture1.generate_blocks( 63 );
    BOOST_REQUIRE_EQUAL( db1.get_witness_schedule_object().num_scheduled_witnesses, 4u );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t fork_point = db1.head_block_num();

    split_side shorter( fixture1, std::set< account_name_type >{ account_name_type( HIVE_INIT_MINER_NAME ) }, init_key );
    split_side longer( fixture2, std::set< account_name_type >{ account_name_type( HIVE_INIT_MINER_NAME "1" ),
      account_name_type( HIVE_INIT_MINER_NAME "2" ), account_name_type( HIVE_INIT_MINER_NAME "3" ) }, init_key );
    produce_split( shorter, longer, db1, 10 * 60 / HIVE_BLOCK_INTERVAL, []( uint32_t ) {} );
    BOOST_REQUIRE_LT( db1.get_last_irreversible_block_num(), fork_point );
    BOOST_REQUIRE_GT( db2.head_block_num(), db1.head_block_num() );
    BOOST_REQUIRE_GT( db1.head_block_num(), fork_point + 2 * HIVE_MAX_WITNESSES + 2 );

    const auto first = fixture2.get_block_reader().get_block_by_number( fork_point + 1 );
    const account_name_type other = first->get_block_header().witness == HIVE_INIT_MINER_NAME "1" ?
                                    HIVE_INIT_MINER_NAME "2" : HIVE_INIT_MINER_NAME "1";
    BOOST_CHECK_EQUAL( push_fork_block( fixture1, block_by( first->get_block_header().previous, other,
                                                            first->get_block_header().timestamp, init_key ) ),
                       fork_block_outcome::refused_for_producer );

    BOOST_CHECK( deliver_chain_above( fixture2, fixture1.get_chain_plugin(), fork_point ).empty() );
    BOOST_CHECK_EQUAL( db1.head_block_id(), db2.head_block_id() );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// Any number of blocks may come at one height, so the block number collision and the refused block are logged once
/// per height: blocks of the head's height on its parent make one collision line, blocks on the head whose producer
/// signature doesn't match make one refused-block line. At the next height, one more of each.
BOOST_FIXTURE_TEST_CASE( fork_block_logs_written_once_per_height, clean_database_fixture )
{
  try {
    struct line_counter : public fc::appender
    {
      virtual void log( const fc::log_message& m ) override
      {
        const std::string& format = m.get_format();
        if( format.rfind( "Encountered block num collision", 0 ) == 0 )
          ++collisions;
        else if( format.rfind( "Not applying block", 0 ) == 0 )
          ++refused;
      }
      std::atomic< uint32_t > collisions = 0;
      std::atomic< uint32_t > refused = 0;
    };

    generate_blocks( 3 );
    hive::plugins::chain::chain_plugin& chain = get_chain_plugin();
    BOOST_REQUIRE( fc::logger::get( DEFAULT_LOGGER ).is_enabled( fc::log_level::info ) );
    auto counter = fc::shared_ptr< line_counter >( new line_counter() );
    autoscope remove_counter( [&]() { fc::logger::get( DEFAULT_LOGGER ).remove_appender( counter ); } );
    fc::logger::get( DEFAULT_LOGGER ).add_appender( counter );

    const uint32_t blocks_per_height = 5;
    for( uint32_t height = 1; height <= 2; ++height )
    {
      const auto head = get_block_reader().head_block();
      const block_header& head_header = head->get_block_header();
      const std::string scheduled = db->get_witness_schedule_object().current_shuffled_witnesses[ 0 ];
      for( uint32_t i = 1; i <= blocks_per_height; ++i )
      {
        const auto sibling = signed_block_on( head_header.previous, scheduled, head_header.timestamp + i, init_account_priv_key );
        existing_block_flow_control block_ctrl( sibling );
        chain.push_block( block_ctrl );
        BOOST_REQUIRE( block_ctrl.ignored() );
        BOOST_REQUIRE( get_block_reader().is_known_block( sibling->get_block_id() ) );
      }
      BOOST_CHECK_EQUAL( counter->collisions.load(), height );

      for( uint32_t i = 0; i < blocks_per_height; ++i )
      {
        const auto mismatched = signed_block_on( head->get_block_id(), scheduled, head_header.timestamp + HIVE_BLOCK_INTERVAL,
                                                 fc::ecc::private_key::generate() );
        p2p_block_flow_control block_ctrl( mismatched, database::skip_nothing );
        chain.push_block( block_ctrl );
        BOOST_REQUIRE( block_ctrl.refused() );
      }
      BOOST_CHECK_EQUAL( counter->refused.load(), height );

      generate_block();
      BOOST_REQUIRE( db->head_block_id() != head->get_block_id() );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( duplicate_transactions )
{
  try {
    fc::temp_directory dir1( hive::utilities::temp_directory_path() ),
                  dir2( hive::utilities::temp_directory_path() );
    appbase::application app;  
    SET_UP_FIXTURE_SUFFIX( dir1.path().string(), 1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture1.get_logging_config();
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    witness::block_producer bp1( chain_plugin1 );
    BOOST_CHECK( db1.get_chain_id() == db2.get_chain_id() );

    auto skip_sigs = database::skip_transaction_signatures | database::skip_authority_check;

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    public_key_type init_account_pub_key  = init_account_priv_key.get_public_key();

    {
      //Generate an empty block, because `runtime_expiration` for every transaction is set only when `head_block_num() > 0`
      auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
        init_account_priv_key, skip_sigs );
      PUSH_BLOCK( chain_plugin2, b, skip_sigs );
    }

    signed_transaction trx;
    account_create_operation cop;
    cop.new_account_name = "alice";
    cop.creator = HIVE_INIT_MINER_NAME;
    cop.owner = authority(1, init_account_pub_key, 1);
    cop.active = cop.owner;
    trx.operations.push_back(cop);
    trx.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx, init_account_priv_key, skip_sigs );

    trx = decltype(trx)();
    transfer_operation t;
    t.from = HIVE_INIT_MINER_NAME;
    t.to = "alice";
    t.amount = asset(500,HIVE_SYMBOL);
    trx.operations.push_back(t);
    trx.set_expiration( db1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    PUSH_TX( chain_plugin1, trx, init_account_priv_key, skip_sigs );

    HIVE_CHECK_THROW(PUSH_TX( chain_plugin1, trx, init_account_priv_key, skip_sigs ), fc::exception);

    auto b = GENERATE_BLOCK( bp1, db1.get_slot_time(1), db1.get_scheduled_witness(1),
      init_account_priv_key, skip_sigs );
    PUSH_BLOCK( chain_plugin2, b, skip_sigs );

    HIVE_CHECK_THROW(PUSH_TX( chain_plugin1, trx, init_account_priv_key, skip_sigs ), fc::exception);
    HIVE_CHECK_THROW(PUSH_TX( chain_plugin2, trx, init_account_priv_key, skip_sigs ), fc::exception);
    BOOST_CHECK_EQUAL(db1.get_balance( "alice", HIVE_SYMBOL ).amount.value, 500);
    BOOST_CHECK_EQUAL(db2.get_balance( "alice", HIVE_SYMBOL ).amount.value, 500);
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( tapos )
{
  try {
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE( true /*REMOVE_DB_FILES*/, data_dir.path().string() );
    witness::block_producer bp1( chain_plugin );

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    public_key_type init_account_pub_key  = init_account_priv_key.get_public_key();

    auto b = GENERATE_BLOCK( bp1, db.get_slot_time(1), db.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );

    BOOST_TEST_MESSAGE( "Creating a transaction with reference block" );
    idump((db.head_block_id()));
    signed_transaction trx;
    //This transaction must be in the next block after its reference, or it is invalid.
    trx.set_reference_block( db.head_block_id() );

    account_create_operation cop;
    cop.new_account_name = "alice";
    cop.creator = HIVE_INIT_MINER_NAME;
    cop.owner = authority(1, init_account_pub_key, 1);
    cop.active = cop.owner;
    trx.operations.push_back(cop);
    trx.set_expiration( db.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );

    BOOST_TEST_MESSAGE( "Pushing Pending Transaction" );
    idump((trx));
    PUSH_TX( chain_plugin, trx, init_account_priv_key );
    BOOST_TEST_MESSAGE( "Generating a block" );
    b = GENERATE_BLOCK( bp1, db.get_slot_time(1), db.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    trx.clear();

    transfer_operation t;
    t.from = HIVE_INIT_MINER_NAME;
    t.to = "alice";
    t.amount = asset(50,HIVE_SYMBOL);
    trx.operations.push_back(t);
    trx.set_expiration( db.head_block_time() + fc::seconds(2) );
    idump((trx)(db.head_block_time()));
    b = GENERATE_BLOCK( bp1, db.get_slot_time(1), db.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    idump((b->get_block()));
    b = GENERATE_BLOCK( bp1, db.get_slot_time(1), db.get_scheduled_witness(1),
      init_account_priv_key, database::skip_nothing );
    BOOST_REQUIRE_THROW( PUSH_TX(chain_plugin, trx, init_account_priv_key, 0/*database::skip_transaction_signatures | database::skip_authority_check*/), fc::exception );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_FIXTURE_TEST_CASE( optional_tapos, clean_database_fixture )
{
  try
  {
    idump((db->get_account("initminer")));
    ACTORS( DEFAULT_VESTING, (alice)(bob) );

    generate_block();

    BOOST_TEST_MESSAGE( "Create transaction" );

    fund( "alice", HIVE_asset( 1'000'000 ) );
    transfer_operation op;
    op.from = "alice";
    op.to = "bob";
    op.amount = asset(1000,HIVE_SYMBOL);
    signed_transaction tx;
    tx.operations.push_back( op );

    BOOST_TEST_MESSAGE( "ref_block_num=0, ref_block_prefix=0" );

    tx.ref_block_num = 0;
    tx.ref_block_prefix = 0;
    tx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
    push_transaction( tx, alice_private_key );

    BOOST_TEST_MESSAGE( "proper ref_block_num, ref_block_prefix" );

    tx.set_reference_block( db->head_block_id() );
    push_transaction( tx, alice_private_key );

    BOOST_TEST_MESSAGE( "ref_block_num=0, ref_block_prefix=12345678" );

    tx.ref_block_num = 0;
    tx.ref_block_prefix = 0x12345678;
    HIVE_REQUIRE_THROW( push_transaction( tx, alice_private_key ), transaction_tapos_exception );

    BOOST_TEST_MESSAGE( "ref_block_num=1, ref_block_prefix=12345678" );

    tx.ref_block_num = 1;
    tx.ref_block_prefix = 0x12345678;
    HIVE_REQUIRE_THROW( push_transaction( tx, alice_private_key ), transaction_tapos_exception );

    BOOST_TEST_MESSAGE( "ref_block_num=9999, ref_block_prefix=12345678" );

    tx.ref_block_num = 9999;
    tx.ref_block_prefix = 0x12345678;
    HIVE_REQUIRE_THROW( push_transaction( tx, alice_private_key ), transaction_tapos_exception );
  }
  catch (fc::exception& e)
  {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_FIXTURE_TEST_CASE( double_sign_check, clean_database_fixture )
{ try {
  generate_block();
  ACTOR( DEFAULT_VESTING, bob );
  share_type amount = 1000;

  signed_transaction trx;
  transfer_operation t;
  t.from = HIVE_INIT_MINER_NAME;
  t.to = "bob";
  t.amount = asset(amount,HIVE_SYMBOL);
  trx.operations.push_back(t);
  trx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
  trx.validate();

  push_transaction( trx, init_account_priv_key );

  trx.operations.clear();
  t.from = "bob";
  t.to = HIVE_INIT_MINER_NAME;
  t.amount = asset(amount/2,HIVE_SYMBOL);
  trx.operations.push_back(t);
  trx.validate();

  BOOST_TEST_MESSAGE( "Verify that not-signing causes an exception" );
  HIVE_REQUIRE_THROW( push_transaction(trx), tx_missing_active_auth );

  BOOST_TEST_MESSAGE( "Verify that double-signing causes an exception" );
  HIVE_REQUIRE_THROW( push_transaction(trx, {bob_private_key, bob_private_key} ), tx_duplicate_sig );

  BOOST_TEST_MESSAGE( "Up to HF28 it was a verify that signing with an extra, unused key fails. Now the transaction passes." );
  push_transaction( trx, { bob_private_key, generate_private_key( "bogus" ) } );

  BOOST_TEST_MESSAGE( "Verify that signing once with the proper key passes" );
  trx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION - HIVE_BLOCK_INTERVAL );
  push_transaction( trx, bob_private_key );

} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE( pop_block_twice, clean_database_fixture )
{
  try
  {
    uint32_t skip_flags = (
        database::skip_witness_signature
      | database::skip_transaction_signatures
      | database::skip_authority_check
      );

    // Sam is the creator of accounts
    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    private_key_type sam_key = generate_private_key( "sam" );
    account_create( "sam", sam_key.get_public_key() );

    //Get a sane head block time
    generate_block( skip_flags );

    transaction tx;
    signed_transaction ptx;

    db->get_account( HIVE_INIT_MINER_NAME );
    // transfer from committee account to Sam account
    fund( "sam", HIVE_asset( 100'000 ) );

    generate_block(skip_flags);

    account_create( "alice", generate_private_key( "alice" ).get_public_key() );
    generate_block(skip_flags);
    account_create( "bob", generate_private_key( "bob" ).get_public_key() );
    generate_block(skip_flags);

    db->pop_block();
    db->pop_block();
  } catch(const fc::exception& e) {
    edump( (e.to_detail_string()) );
    throw;
  }
}

BOOST_FIXTURE_TEST_CASE( rsf_missed_blocks, clean_database_fixture )
{
  try
  {
    generate_block();

    auto rsf = [&]() -> string
    {
      fc::uint128 rsf = db->get_dynamic_global_properties().get_recent_slots_filled();
      string result = "";
      result.reserve(128);
      for( int i=0; i<128; i++ )
      {
        result += ((fc::uint128_low_bits(rsf) & 1) == 0) ? '0' : '1';
        rsf >>= 1;
      }
      return result;
    };

    auto pct = []( uint32_t x ) -> uint32_t
    {
      return uint64_t( HIVE_100_PERCENT ) * x / 128;
    };

    BOOST_TEST_MESSAGE("checking initial participation rate" );
    BOOST_CHECK_EQUAL( rsf(),
      "1111111111111111111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), static_cast<uint32_t>(HIVE_100_PERCENT) );

    BOOST_TEST_MESSAGE("Generating a block skipping 1" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 1 );
    BOOST_CHECK_EQUAL( rsf(),
      "0111111111111111111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(127) );

    BOOST_TEST_MESSAGE("Generating a block skipping 1" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 1 );
    BOOST_CHECK_EQUAL( rsf(),
      "0101111111111111111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(126) );

    BOOST_TEST_MESSAGE("Generating a block skipping 2" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 2 );
    BOOST_CHECK_EQUAL( rsf(),
      "0010101111111111111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(124) );

    BOOST_TEST_MESSAGE("Generating a block for skipping 3" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 3 );
    BOOST_CHECK_EQUAL( rsf(),
      "0001001010111111111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(121) );

    BOOST_TEST_MESSAGE("Generating a block skipping 5" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 5 );
    BOOST_CHECK_EQUAL( rsf(),
      "0000010001001010111111111111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(116) );

    BOOST_TEST_MESSAGE("Generating a block skipping 8" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 8 );
    BOOST_CHECK_EQUAL( rsf(),
      "0000000010000010001001010111111111111111111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(108) );

    BOOST_TEST_MESSAGE("Generating a block skipping 13" );
    generate_block( ~database::skip_fork_db, init_account_priv_key, 13 );
    BOOST_CHECK_EQUAL( rsf(),
      "0000000000000100000000100000100010010101111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(95) );

    BOOST_TEST_MESSAGE("Generating a block skipping none" );
    generate_block();
    BOOST_CHECK_EQUAL( rsf(),
      "1000000000000010000000010000010001001010111111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(95) );

    BOOST_TEST_MESSAGE("Generating a block" );
    generate_block();
    BOOST_CHECK_EQUAL( rsf(),
      "1100000000000001000000001000001000100101011111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(95) );

    generate_block();
    BOOST_CHECK_EQUAL( rsf(),
      "1110000000000000100000000100000100010010101111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(95) );

    generate_block();
    BOOST_CHECK_EQUAL( rsf(),
      "1111000000000000010000000010000010001001010111111111111111111111"
      "1111111111111111111111111111111111111111111111111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(95) );

    generate_block( ~database::skip_fork_db, init_account_priv_key, 64 );
    BOOST_CHECK_EQUAL( rsf(),
      "0000000000000000000000000000000000000000000000000000000000000000"
      "1111100000000000001000000001000001000100101011111111111111111111"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(31) );

    generate_block( ~database::skip_fork_db, init_account_priv_key, 32 );
    BOOST_CHECK_EQUAL( rsf(),
      "0000000000000000000000000000000010000000000000000000000000000000"
      "0000000000000000000000000000000001111100000000000001000000001000"
    );
    BOOST_CHECK_EQUAL( db->witness_participation_rate(), pct(8) );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_FIXTURE_TEST_CASE( skip_block, clean_database_fixture )
{
  try
  {
    BOOST_TEST_MESSAGE( "Skipping blocks through db" );
    BOOST_REQUIRE_EQUAL( db->head_block_num(), 2 );

    witness::block_producer bp( get_chain_plugin() );
    unsigned int init_block_num = db->head_block_num();
    int miss_blocks = fc::minutes( 1 ).to_seconds() / HIVE_BLOCK_INTERVAL;
    auto witness = db->get_scheduled_witness( miss_blocks );
    auto block_time = db->get_slot_time( miss_blocks );
    GENERATE_BLOCK( bp, block_time , witness, init_account_priv_key );

    BOOST_CHECK_EQUAL( db->head_block_num(), init_block_num + 1 );
    BOOST_CHECK_EQUAL( db->head_block_time(), block_time );

    BOOST_TEST_MESSAGE( "Generating a block through fixture" );
    generate_block();

    BOOST_CHECK_EQUAL( db->head_block_num(), init_block_num + 2 );
    BOOST_CHECK_EQUAL( db->head_block_time(), block_time + HIVE_BLOCK_INTERVAL );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_FIXTURE_TEST_CASE( hardfork_test, hived_fixture )
{
  try
  {
    try {

    ah_plugin_type* ah_plugin = nullptr;

    postponed_init(
      {
        config_line_t( { "plugin", { HIVE_ACCOUNT_HISTORY_ROCKSDB_PLUGIN_NAME } } ),
        config_line_t( { "shared-file-size", { std::to_string( 1024 * 1024 * shared_file_size_small ) } } )
      },
      &ah_plugin
    );

    init_account_pub_key = init_account_priv_key.get_public_key();

    generate_blocks( 2 );

    vest( HIVE_INIT_MINER_NAME, HIVE_asset( 10'000 ) );

    // Fill up the rest of the required miners
    for( int i = HIVE_NUM_INIT_MINERS; i < HIVE_MAX_WITNESSES; i++ )
    {
      account_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), init_account_pub_key );
      fund( HIVE_INIT_MINER_NAME + fc::to_string( i ), HIVE_MIN_PRODUCER_REWARD );
      witness_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), init_account_priv_key, "foo.bar", init_account_pub_key, HIVE_MIN_PRODUCER_REWARD );
    }

    validate_database();
    } catch ( const fc::exception& e )
    {
      edump( (e.to_detail_string()) );
      throw;
    }

    BOOST_TEST_MESSAGE( "Check hardfork not applied at genesis" );
    BOOST_REQUIRE( db->has_hardfork( 0 ) );
    BOOST_REQUIRE( !db->has_hardfork( HIVE_HARDFORK_0_1 ) );

    BOOST_TEST_MESSAGE( "Generate blocks up to the hardfork time and check hardfork still not applied" );
    generate_blocks( fc::time_point_sec( HIVE_HARDFORK_0_1_TIME - HIVE_BLOCK_INTERVAL ), true );

    BOOST_REQUIRE( db->has_hardfork( 0 ) );
    BOOST_REQUIRE( !db->has_hardfork( HIVE_HARDFORK_0_1 ) );

    const auto& ah_idx = db->get_index< hive::plugins::account_history_rocksdb::volatile_operation_index, by_id >();
    auto itr = ah_idx.end();
    itr--;

    const auto last_ah_id = itr->get_id();

    BOOST_TEST_MESSAGE( "Generate a block and check hardfork is applied" );
    generate_block();

    string op_msg = "Testnet: Hardfork applied";

    itr = ah_idx.upper_bound(last_ah_id);
    /// Skip another producer_reward_op generated at last produced block
    ++itr;

    ilog("Looked up AH-id: ${a}, found: ${i}", ("a", last_ah_id)("i", itr->get_id()));

    /// Original AH record points (by_id) actual operation data. We need to query for it again
    hive::protocol::operation last_op;
    fc::raw::unpack_from_vector(itr->serialized_op, last_op);

    BOOST_REQUIRE( db->has_hardfork( 0 ) );
    BOOST_REQUIRE( db->has_hardfork( HIVE_HARDFORK_0_1 ) );
    operation hardfork_vop = hardfork_operation( HIVE_HARDFORK_0_1 );

    BOOST_REQUIRE(last_op == hardfork_vop);
    BOOST_REQUIRE_EQUAL( itr->timestamp, db->head_block_time() );

    BOOST_TEST_MESSAGE( "Testing hardfork is only applied once" );
    generate_block();

    auto processed_op = last_op;

    /// Continue (starting from last HF op position), but skip last HF op
    for(++itr; itr != ah_idx.end(); ++itr)
    {
      fc::raw::unpack_from_vector(itr->serialized_op, processed_op);
    }

      /// There shall be no more hardfork ops after last one.
    BOOST_REQUIRE_NE( processed_op.which(), hardfork_vop.which() );

    BOOST_REQUIRE( db->has_hardfork( 0 ) );
    BOOST_REQUIRE( db->has_hardfork( HIVE_HARDFORK_0_1 ) );

    /// Search again for pre-HF operation
    itr = ah_idx.upper_bound(last_ah_id);
    /// Skip another producer_reward_op generated at last produced block
    ++itr;

    /// Here last HF vop shall be pointed, with its original time.
    BOOST_REQUIRE_EQUAL( itr->timestamp, db->head_block_time() - HIVE_BLOCK_INTERVAL );

  }
  catch( fc::exception& e )
  {
    throw e;
  }
  catch( std::exception& e )
  {
    throw e;
  }
}

BOOST_FIXTURE_TEST_CASE( generate_block_size, clean_database_fixture )
{
  try
  {
    db_plugin->debug_update( [=]( database& db )
    {
      db.modify( db.get_dynamic_global_properties(), [&]( dynamic_global_property_object& gpo )
      {
        gpo.set_maximum_block_size( HIVE_MIN_BLOCK_SIZE_LIMIT );
      });
    });
    generate_block();

    signed_transaction tx;
    tx.set_expiration( db->head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );

    transfer_operation op;
    op.from = HIVE_INIT_MINER_NAME;
    op.to = HIVE_TEMP_ACCOUNT;
    op.amount = asset( 1000, HIVE_SYMBOL );

    // tx minus op is 79 bytes
    // op is 33 bytes (32 for op + 1 byte static variant tag)
    // total is 65254
    // Original generation logic only allowed 115 bytes for the header
    // We are targetting a size (minus header) of 65421 which creates a block of "size" 65535
    // This block will actually be larger because the header estimates is too small

    for( size_t i = 0; i < 1975; i++ )
    {
      tx.operations.push_back( op );
    }

    push_transaction( tx, init_account_priv_key );

    // Second transaction, tx minus op is 78 (one less byte for operation vector size)
    // We need a 88 byte op. We need a 22 character memo (1 byte for length) 55 = 32 (old op) + 55 + 1
    op.memo = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ123";
    tx.clear();
    tx.operations.push_back( op );
    push_transaction( tx, init_account_priv_key );

    generate_block();

    // The last transfer should have been delayed due to size
    auto head_block = get_block_reader().get_block_by_number( db->head_block_num() );
    BOOST_REQUIRE_EQUAL( head_block->get_block().transactions.size(), 1 );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( set_lower_lib_then_current )
{
  try {
    // this is required to reproduce issue with setting last irreversible block
    // before block number HIVE_START_MINER_VOTING_BLOCK, if not then other test should be added
    BOOST_REQUIRE_LT( HIVE_MAX_WITNESSES + 1, HIVE_START_MINER_VOTING_BLOCK );

    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE( true /*REMOVE_DB_FILES*/, data_dir.path().string() );
    witness::block_producer bp( chain_plugin );

    auto init_account_priv_key  = fc::ecc::private_key::regenerate(fc::sha256::hash(string("init_key")) );
    {
      uint32_t head_block_to_check = HIVE_MAX_WITNESSES - 3;
      for( uint32_t i = 0; i < head_block_to_check; ++i )
      {
        GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
          init_account_priv_key, database::skip_nothing );
      }

      db.set_last_irreversible_block_num(db.head_block_num());
      GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
    }

    {
      uint32_t head_block_to_check = (HIVE_MAX_WITNESSES + HIVE_START_MINER_VOTING_BLOCK) / 2;
      for( uint32_t i = db.head_block_num(); i < head_block_to_check; ++i )
      {
        GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
          init_account_priv_key, database::skip_nothing );
      }

      db.set_last_irreversible_block_num(db.head_block_num());
      GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
    }

    {
      uint32_t head_block_to_check = HIVE_START_MINER_VOTING_BLOCK + 3;
      for( uint32_t i = db.head_block_num(); i < head_block_to_check; ++i )
      {
        GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
          init_account_priv_key, database::skip_nothing );
      }

      db.set_last_irreversible_block_num(db.head_block_num());
      GENERATE_BLOCK( bp, db.get_slot_time(1), db.get_scheduled_witness(1),
        init_account_priv_key, database::skip_nothing );
    }
  }
  FC_LOG_AND_RETHROW()
}

#define SET_UP_DATABASE( NAME, THREAD_POOL, APP, DATA_DIR_PATH, LOG_HARDFORKS ) \
  database NAME( APP ); \
  { \
  std::shared_ptr< hive::chain::block_storage_i > block_storage_ ## NAME = \
    hive::chain::block_storage_i::create_storage( LEGACY_SINGLE_FILE_BLOCK_LOG, APP, THREAD_POOL ); \
  sync_block_writer sbw_ ## NAME ( *(block_storage_ ## NAME . get()), NAME, APP ); \
  NAME.set_block_writer( &sbw_ ## NAME ); \
  open_test_database( NAME, *(block_storage_ ## NAME .get()), DATA_DIR_PATH, APP, LOG_HARDFORKS ); \
  }
  
BOOST_AUTO_TEST_CASE( safe_closing_database )
{
  try {
    appbase::application app;
    hive::chain::blockchain_worker_thread_pool thread_pool = hive::chain::blockchain_worker_thread_pool( app );
    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    SET_UP_DATABASE( db, thread_pool, app, data_dir.path(), true )
  }
  FC_LOG_AND_RETHROW()
}

template <class BASE>
class test_block_flow_control : public BASE
{
public:
  enum expectation
  {
    START, WRITE_QUEUE_POP, FORK_DB_INSERT,
    FORK_APPLY, FORK_IGNORE, FORK_NORMAL,
    END_OF_TXS, END_OF_BLOCK, END_PROCESSING, END,
    FAILURE
  };

  using BASE::BASE;
  using typename BASE::phase;
  virtual ~test_block_flow_control() = default;

  void expect( expectation x ) { current_expectations.emplace_back( x ); }
  void reset_expectations() { current_expectations.clear(); }
  void verify( phase p ) const
  {
    failure |= ( p != this->current_phase );
    BOOST_CHECK_EQUAL( p, this->current_phase );
  }
  void verify( expectation e ) const
  {
    failure |= current_expectations.empty();
    BOOST_REQUIRE( !current_expectations.empty() );
    expectation expected = current_expectations.front();
    current_expectations.pop_front();
    failure |= ( e != expected );
    BOOST_CHECK_EQUAL( e, expected );
  }
  void check_empty() const
  {
    BOOST_CHECK( !failure && current_expectations.empty() );
  }

  virtual void on_write_queue_pop( uint32_t _inc_txs, uint32_t _ok_txs, uint32_t _fail_auth, uint32_t _fail_no_rc ) const override
  {
    verify( phase::REQUEST );
    BOOST_CHECK( !this->except );
    BASE::on_write_queue_pop( _inc_txs, _ok_txs, _fail_auth, _fail_no_rc );
    verify( expectation::WRITE_QUEUE_POP );
  }

  virtual void on_fork_db_insert() const override
  {
    verify( phase::START );
    BOOST_CHECK( !this->except );
    BASE::on_fork_db_insert();
    verify( expectation::FORK_DB_INSERT );
  }
  virtual void on_fork_apply() const override
  {
    verify( phase::FORK_DB );
    BOOST_CHECK( !this->except );
    BASE::on_fork_apply();
    verify( expectation::FORK_APPLY );
  }
  virtual void on_fork_ignore() const override
  {
    verify( phase::FORK_DB );
    BOOST_CHECK( !this->except );
    BASE::on_fork_ignore();
    verify( expectation::FORK_IGNORE );
  }
  virtual void on_fork_normal() const override
  {
    verify( phase::FORK_DB );
    BOOST_CHECK( !this->except );
    BASE::on_fork_normal();
    verify( expectation::FORK_NORMAL );
  }
  virtual void on_end_of_transactions() const override
  {
    if( this->current_phase == phase::FORK_APPLY )
      verify( phase::FORK_APPLY );
    else
      verify( phase::FORK_NORMAL );
    BOOST_CHECK( !this->except );
    BASE::on_end_of_transactions();
    verify( expectation::END_OF_TXS );
  }
  virtual void on_end_of_apply_block() const override
  {
    if( this->current_phase == phase::FORK_IGNORE )
      verify( phase::FORK_IGNORE );
    else
      verify( phase::TXS_EXECUTED );
    BOOST_CHECK( !this->except );
    BASE::on_end_of_apply_block();
    verify( expectation::END_OF_BLOCK );
  }

  virtual void on_end_of_processing( uint32_t _exp_txs, uint32_t _fail_txs, uint32_t _ok_txs, uint32_t _post_txs, uint32_t _drop_txs, size_t _mempool_size, uint32_t _lib ) const override
  {
    // pending transactions are actually reapplied even after failed block and that is before exception
    // is passed to the block flow control; it means we can't be sure on what is current phase
    BASE::on_end_of_processing( _exp_txs, _fail_txs, _ok_txs, _post_txs, _drop_txs, _mempool_size, _lib );
    verify( expectation::END_PROCESSING );
  }

  virtual void on_failure( const fc::exception& e ) const override
  {
    BOOST_CHECK( !this->except ); //another exception notification should not happen during exception handling
    BASE::on_failure( e );
    verify( expectation::FAILURE );
  }
  virtual void on_worker_done( appbase::application& app ) const override
  {
    if( !this->except ) //called even in case of block failure
      verify( phase::END );
    BASE::on_worker_done( app );
    verify( expectation::END );
  }

private:
  mutable std::list< expectation > current_expectations;
  mutable bool failure = false;
};

BOOST_FIXTURE_TEST_CASE( block_flow_control_generation, clean_database_fixture )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing block flow during generation" );

    witness::block_producer bp( get_chain_plugin() );

    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );

    test_block_flow_control<generate_block_flow_control> bfc( db->get_slot_time(1),
      db->get_scheduled_witness(1), init_account_priv_key, database::skip_nothing );

    bfc.expect( bfc.WRITE_QUEUE_POP );
    bfc.expect( bfc.FORK_DB_INSERT );
    bfc.expect( bfc.FORK_NORMAL );
    bfc.expect( bfc.END_OF_TXS );
    bfc.expect( bfc.END_OF_BLOCK );
    bfc.expect( bfc.END_PROCESSING );
    bfc.expect( bfc.END );

    // since we are not running through full regular path (through witness and chain plugin)
    // we have to manually call those phases (we can't just skip expectations because phase tracking
    // will not work correctly)
    bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
    bp.generate_block( &bfc );
    bfc.on_worker_done( theApp ); //normally called by chain plugin
    bfc.check_empty();
  }
  FC_LOG_AND_RETHROW()
}

class test_promise : public fc::promise<void>
{
public:
  test_promise( const database& _db, const block_flow_control& _bfc )
    : fc::promise<void>("test"), db(_db), bfc( _bfc )
  {
    on_complete( [this]( const fc::exception_ptr& e ){
      if( !bfc.ignored() && !bfc.get_exception() )
        BOOST_CHECK_EQUAL( db.get_processed_block_id(), bfc.get_full_block()->get_block_id() );
      fulfilled = true;
    } );
  }

  virtual ~test_promise() { BOOST_CHECK( fulfilled ); }

private:
  const database& db;
  const block_flow_control& bfc;
  bool fulfilled = false;
};

BOOST_AUTO_TEST_CASE( block_flow_control_p2p )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing block flow during p2p block push" );

    fc::temp_directory data_dir_bp1( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir_bp1.path().string(), _bp1, fc::optional< fc::logging_config >() );
    auto common_logging_config = fixture_bp1.get_logging_config();
    witness::block_producer bp1( chain_plugin_bp1 );

    fc::temp_directory data_dir_bp2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir_bp2.path().string(), _bp2, common_logging_config );
    witness::block_producer bp2( chain_plugin_bp2 );

    fc::temp_directory data_dir_( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( data_dir_.path().string(), _, common_logging_config );

    auto report_block = []( const database& db, const std::shared_ptr<full_block_type>& block, const char* suffix )
    {
      ilog( "block #${b} (${id}) with ts ${t} ${suffix}", ( "b", block->get_block_num() )
        ( "id", block->get_block_id() )( "t", block->get_block_header().timestamp )( suffix ) );
      ilog( "head is #${b} (${id})", ( "b", db.head_block_num() )( "id", db.head_block_id() ) );
    };

    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    auto block = GENERATE_BLOCK( bp1, db_bp1.get_slot_time( 1 ), db_bp1.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp1, block, "generated by BP1" );

    PUSH_BLOCK( chain_plugin_bp2, block );
    report_block( db_bp2, block, "pushed to BP2" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_NORMAL );
      bfc.expect( bfc.END_OF_TXS );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      // since we are not running through full regular path (through p2p and chain plugin)
      // we have to manually call those phases (we can't just skip expectations because phase tracking
      // will not work correctly)
      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_.push_block( bfc );
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block, "pushed to DB" );
    }

    // produce couple more blocks and push to all databases
    for( int i = 1; i < 3; ++i )
    {
      block = GENERATE_BLOCK( bp1, db_bp1.get_slot_time( 1 ), db_bp1.get_scheduled_witness( 1 ),
        init_account_priv_key, database::skip_nothing );
      report_block( db_bp1, block, "generated by BP1" );
      PUSH_BLOCK( chain_plugin_bp2, block );
      report_block( db_bp2, block, "pushed to BP2" );
      PUSH_BLOCK( chain_plugin_, block );
      report_block( db_, block, "pushed to DB" );
    }

    {
      custom_json_operation op;
      op.required_posting_auths.emplace( HIVE_INIT_MINER_NAME );
      op.id = "test";
      op.json = "{}";
      signed_transaction tx;
      tx.set_expiration( db_bp1.head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
      tx.operations.push_back( op );
      auto pack = serialization_mode_controller::get_current_pack();
      full_transaction_ptr ftx = full_transaction_type::create_from_signed_transaction( tx, pack, false );
      ftx->sign_transaction( std::vector<fc::ecc::private_key>{ init_account_priv_key }, db_bp1.get_chain_id(), pack );
      // push transaction only to one database, so other one can produce different block
      chain_plugin_bp1.push_transaction( ftx, database::skip_nothing );
    }

    auto block1 = GENERATE_BLOCK( bp1, db_bp1.get_slot_time( 1 ), db_bp1.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp1, block1, "generated by BP1" );
    PUSH_BLOCK( chain_plugin_, block1 );
    report_block( db_, block1, "pushed to DB" );

    BOOST_TEST_MESSAGE( "Testing block flow during duplicate block push" );
    // normally it should never happen because p2p only asks for the block from one peer, however
    // there is still dual block_message mechanism from pre-HF26 times which might cause the same
    // block to arrive twice (HF26+ compatible nodes should never use ond block_message id, but there
    // is possibility of syncing with pre-HF26 node too)

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block1, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_IGNORE );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_.push_block( bfc );
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block1, "pushed to DB" );
    }

    auto block2 = GENERATE_BLOCK( bp2, db_bp2.get_slot_time( 1 ), db_bp2.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp2, block2, "generated by BP2" );

    BOOST_TEST_MESSAGE( "Testing block flow during double produced block push" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block2, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_IGNORE );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_.push_block( bfc );
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block2, "pushed to DB" );
    }

    PUSH_BLOCK( chain_plugin_bp2, block1 );
    report_block( db_bp2, block1, "pushed to BP2" );
    // db_bp1: block1 as main fork, block2 not present
    // db_bp2: block2 as main fork, block1 as ignored alternative
    // db: block1 as main fork, block2 as ignored alternative

    block = block2; // save that block aside - it will be needed later
    block2 = GENERATE_BLOCK( bp2, db_bp2.get_slot_time( 1 ), db_bp2.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp2, block2, "generated by BP2" );

    BOOST_TEST_MESSAGE( "Testing block flow during regular fork" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block2, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_APPLY );
      bfc.expect( bfc.END_OF_TXS );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_.push_block( bfc );
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block2, "pushed to DB" );
    }

    BOOST_TEST_MESSAGE( "Testing block flow during unlinkable block push" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block2, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      // a block that doesn't link changes nothing in the state, so the pending transactions stay as they are
      bfc.expect( bfc.FAILURE );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_bp1, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      try
      {
        chain_plugin_bp1.push_block( bfc );
      }
      catch( const unlinkable_block_exception& ex )
      {
        bfc.on_failure( ex ); //normally called by chain plugin
      }
      bfc.on_worker_done( fixture_bp1.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_bp1, block2, "pushed to BP1" );
      // now db_bp1 is still on its own fork but has block2 as unlinked item
    }

    BOOST_TEST_MESSAGE( "Testing block flow during regular fork with out of order block" );

    {
      // we are now applying previously saved block so the block2 that is unlinked in db_bp1 becomes linked
      // and causes new fork to be longer than current one for that node
      test_block_flow_control<p2p_block_flow_control> bfc( block, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_APPLY );
      bfc.expect( bfc.END_OF_TXS );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_bp1, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_bp1.push_block( bfc );
      bfc.on_worker_done( fixture_bp1.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_bp1, block, "pushed to BP1" );
    }

    // all three nodes are now on the same fork

    block1 = GENERATE_BLOCK( bp1, db_bp1.get_slot_time( 1 ), db_bp1.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp1, block1, "generated by BP1" );
    PUSH_BLOCK( chain_plugin_bp2, block1 );
    report_block( db_bp2, block1, "pushed to BP2" );
    block2 = GENERATE_BLOCK( bp2, db_bp2.get_slot_time( 1 ), db_bp2.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp2, block2, "generated by BP2" );
    PUSH_BLOCK( chain_plugin_bp1, block2 );
    report_block( db_bp1, block2, "pushed to BP1" );
    block = block1; // save that block aside - it will be needed later
    block1 = GENERATE_BLOCK( bp1, db_bp1.get_slot_time( 1 ), db_bp1.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing );
    report_block( db_bp1, block1, "generated by BP1" );
    PUSH_BLOCK( chain_plugin_bp2, block1 );
    report_block( db_bp2, block1, "pushed to BP2" );

    // db is missing block -> block2 -> block1; let's put them in but in reverse order

    try
    {
      PUSH_BLOCK( chain_plugin_, block1 );
    }
    catch( const unlinkable_block_exception& ex )
    {
      report_block( db_, block1, "pushed to DB" );
    }

    BOOST_TEST_MESSAGE( "Testing block flow during unlinkable block push that can form link with other unlinkable" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block2, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      // a block that doesn't link changes nothing in the state, so the pending transactions stay as they are
      bfc.expect( bfc.FAILURE );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      try
      {
        chain_plugin_.push_block( bfc );
      }
      catch( const unlinkable_block_exception& ex )
      {
        bfc.on_failure( ex ); //normally called by chain plugin
      }
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block2, "pushed to DB" );
      // now db still have not moved, but has two blocks already that could form a link
    }

    BOOST_TEST_MESSAGE( "Testing block flow during normal block push with out of order block" );

    {
      test_block_flow_control<p2p_block_flow_control> bfc( block, database::skip_nothing );
      bfc.expect( bfc.WRITE_QUEUE_POP );
      bfc.expect( bfc.FORK_DB_INSERT );
      bfc.expect( bfc.FORK_NORMAL );
      bfc.expect( bfc.END_OF_TXS );
      bfc.expect( bfc.END_OF_BLOCK );
      bfc.expect( bfc.END_PROCESSING );
      bfc.expect( bfc.END );
      fc::promise<void>::ptr promise( new test_promise( db_, bfc ) );
      bfc.attach_promise( promise );

      bfc.on_write_queue_pop( 0, 0, 0, 0 ); //normally called by chain plugin
      chain_plugin_.push_block( bfc );
      bfc.on_worker_done( fixture_.theApp ); //normally called by chain plugin
      bfc.check_empty();
      report_block( db_, block, "pushed to DB" );
    }

    // check if all nodes are on the same fork
    BOOST_CHECK_EQUAL( db_.head_block_id(), db_bp1.head_block_id() );
    BOOST_CHECK_EQUAL( db_.head_block_id(), db_bp2.head_block_id() );
  }
  FC_LOG_AND_RETHROW()
}

// a singleton getter has to return the object a lookup in the current mapping of the state file finds, and fail
// when there is none
template< typename ObjectType, typename Getter >
static void check_singleton_is_current( const ObjectType* current, Getter&& getter )
{
  if( current == nullptr )
  {
    bool failed = false;
    try { getter(); } catch( ... ) { failed = true; }
    BOOST_CHECK( failed );
  }
  else
  {
    BOOST_CHECK( &getter() == current );
  }
}

static void check_singletons_are_current( const database& db )
{
  check_singleton_is_current( db.find< dynamic_global_property_object >(), [&]() -> const auto& { return db.get_dynamic_global_properties(); } );
  check_singleton_is_current( db.find< hardfork_property_object >(), [&]() -> const auto& { return db.get_hardfork_property_object(); } );
  check_singleton_is_current( db.find< feed_history_object >(), [&]() -> const auto& { return db.get_feed_history(); } );
  check_singleton_is_current( db.find< witness_schedule_object >(), [&]() -> const auto& { return db.get_witness_schedule_object(); } );
  check_singleton_is_current( db.find< witness_schedule_object >( witness_schedule_object::id_type( 1 ) ),
    [&]() -> const auto& { return db.get_future_witness_schedule_object(); } );
  check_singleton_is_current( db.find< reward_fund_object, by_name >( HIVE_POST_REWARD_FUND_NAME ), [&]() -> const auto& { return db.get_reward_fund(); } );
  check_singleton_is_current( db.find< rc_resource_param_object >(), [&]() -> const auto& { return db.get_rc_resource_params(); } );
  check_singleton_is_current( db.find< rc_pool_object >(), [&]() -> const auto& { return db.get_rc_pool(); } );
  check_singleton_is_current( db.find< rc_stats_object >( RC_PENDING_STATS_ID ), [&]() -> const auto& { return db.get_rc_pending_stats(); } );
  check_singleton_is_current( db.find< rc_stats_object >( RC_ARCHIVE_STATS_ID ), [&]() -> const auto& { return db.get_rc_archive_stats(); } );
}

// a threshold of 0.01% grows the state file by 1% after every block
static hived_fixture::config_arg_override_t growing_state_file_config( const std::string& data_dir, const std::string& comment_archive )
{
  return hived_fixture::config_arg_override_t{
    hived_fixture::config_line_t( { "shared-file-dir", { data_dir } } ),
    hived_fixture::config_line_t( { "shared-file-size", { std::to_string( 1024 * 1024 * hived_fixture::shared_file_size_small ) } } ),
    hived_fixture::config_line_t( { "shared-file-full-threshold", { "1" } } ),
    hived_fixture::config_line_t( { "shared-file-scale-rate", { "100" } } ),
    hived_fixture::config_line_t( { "comment-archive", { comment_archive } } )
  };
}

static void check_state_file_growth_during_block_processing( const std::string& comment_archive )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing growth of the state file after every produced and every applied block, comment-archive=" + comment_archive );

    fc::temp_directory data_dir_bp( hive::utilities::temp_directory_path() );
    hived_fixture fixture_bp( true /*remove_db_files*/, true /*disable_p2p*/, data_dir_bp.path().string() );
    fixture_bp.postponed_init( growing_state_file_config( data_dir_bp.path().string(), comment_archive ) );
    database& db_bp = *fixture_bp.db;
    hive::plugins::chain::chain_plugin& chain_plugin_bp = fixture_bp.get_chain_plugin();
    witness::block_producer bp( chain_plugin_bp );

    fc::temp_directory data_dir_( hive::utilities::temp_directory_path() );
    hived_fixture fixture_( true /*remove_db_files*/, true /*disable_p2p*/, data_dir_.path().string() );
    fixture_.set_logging_config( fixture_bp.get_logging_config() );
    fixture_.postponed_init( growing_state_file_config( data_dir_.path().string(), comment_archive ) );
    database& db_ = *fixture_.db;
    hive::plugins::chain::chain_plugin& chain_plugin_ = fixture_.get_chain_plugin();

    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );
    // pending transactions are popped before and restored after every block, around the growth of the state file
    auto push_pending_transaction = [&]( hive::plugins::chain::chain_plugin& cp, const std::string& id )
    {
      custom_json_operation op;
      op.required_posting_auths.emplace( HIVE_INIT_MINER_NAME );
      op.id = id;
      op.json = "{}";
      signed_transaction tx;
      tx.set_reference_block( cp.db().head_block_id() );
      tx.set_expiration( cp.db().head_block_time() + HIVE_MAX_TIME_UNTIL_EXPIRATION );
      tx.operations.push_back( op );
      PUSH_TX( cp, tx, init_account_priv_key, database::skip_nothing );
    };

    auto count_index_extensions = []( const database& db )
    {
      size_t count = 0;
      db.for_each_index_extension< hive::chain::index_info >( [&]( std::shared_ptr< hive::chain::index_info > ) { ++count; } );
      return count;
    };
    const size_t index_extensions = count_index_extensions( db_bp );
    BOOST_REQUIRE_GT( index_extensions, 0u );
    BOOST_REQUIRE_EQUAL( count_index_extensions( db_ ), index_extensions );

    // transactions pushed on top of the genesis state are not included in the first block
    PUSH_BLOCK( chain_plugin_, GENERATE_BLOCK( bp, db_bp.get_slot_time( 1 ), db_bp.get_scheduled_witness( 1 ),
      init_account_priv_key, database::skip_nothing ) );

    // stays pending, never included by the producer
    push_pending_transaction( chain_plugin_, "pending" );

    const uint32_t first_block_num = db_bp.head_block_num() + 1;
    int remaps = 0;
    // enough blocks for the irreversible block to move on after the state file has grown
    for( int i = 0; i < 30; ++i )
    {
      const size_t bp_size = db_bp.get_max_memory();
      const size_t size = db_.get_max_memory();
      const void* mapping = db_.get_segment_manager();
      check_singletons_are_current( db_bp );
      check_singletons_are_current( db_ );

      push_pending_transaction( chain_plugin_bp, "produced" + std::to_string( i ) );

      auto block = GENERATE_BLOCK( bp, db_bp.get_slot_time( 1 ), db_bp.get_scheduled_witness( 1 ),
        init_account_priv_key, database::skip_nothing );
      BOOST_REQUIRE_EQUAL( block->get_block_num(), first_block_num + i );
      BOOST_REQUIRE_EQUAL( block->get_full_transactions().size(), 1u );
      BOOST_REQUIRE_GT( db_bp.get_max_memory(), bp_size );

      PUSH_BLOCK( chain_plugin_, block );
      BOOST_REQUIRE_EQUAL( db_.head_block_id(), block->get_block_id() );
      BOOST_REQUIRE_GT( db_.get_max_memory(), size );
      BOOST_REQUIRE_EQUAL( db_._pending_tx.size(), 1u );
      if( db_.get_segment_manager() != mapping )
        ++remaps;
      check_singletons_are_current( db_bp );
      check_singletons_are_current( db_ );
    }
    // otherwise the checks above could not tell a stale singleton from a current one
    BOOST_CHECK_GT( remaps, 0 );

    for( database* db : { &db_bp, &db_ } )
    {
      // the cached irreversible block data has to be the one in the current mapping of the state file
      const auto* irreversible = db->get_segment_manager()->find< irreversible_block_data_type >( "irreversible" ).first;
      BOOST_REQUIRE( irreversible != nullptr );
      BOOST_CHECK_EQUAL( db->get_last_irreversible_object(), irreversible );
      BOOST_CHECK_EQUAL( db->get_last_irreversible_block_num(), irreversible->_irreversible_block_num );
      BOOST_CHECK_EQUAL( count_index_extensions( *db ), index_extensions );
      BOOST_CHECK_GE( db->get_last_irreversible_block_num(), first_block_num );
      if( comment_archive == "MEMORY" )
      {
        // written on every irreversible block, so it only matches if the archive followed the state file to its current mapping
        const auto* archive = db->get_segment_manager()->find< memory_comment_archive::archive_object_type >( "memory_comment_archive" ).first;
        BOOST_REQUIRE( archive != nullptr );
        BOOST_CHECK_EQUAL( archive->last_irreversible_block_num, db->get_last_irreversible_block_num() );
      }
    }
    BOOST_CHECK_EQUAL( db_.get_last_irreversible_block_num(), db_bp.get_last_irreversible_block_num() );
    fixture_bp.validate_database();
    fixture_.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( state_file_grows_during_block_processing )
{
  check_state_file_growth_during_block_processing( "ROCKSDB" );
}

BOOST_AUTO_TEST_CASE( state_file_grows_during_block_processing_with_memory_comment_archive )
{
  check_state_file_growth_during_block_processing( "MEMORY" );
}

BOOST_AUTO_TEST_CASE( state_file_grows_during_replay )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing growth of the state file after every replayed block" );

    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    const uint32_t block_count = 30;
    {
      hived_fixture fixture( true /*remove_db_files*/, true /*disable_p2p*/, data_dir.path().string() );
      fixture.postponed_init( { hived_fixture::config_line_t( { "shared-file-dir", { data_dir.path().string() } } ) } );
      for( uint32_t i = 0; i < block_count; ++i )
        fixture.generate_block();
      BOOST_REQUIRE_EQUAL( fixture.db->head_block_num(), block_count );
      BOOST_REQUIRE_EQUAL( fixture.db->get_max_memory(), 1024 * 1024 * hived_fixture::shared_file_size_small );
    }

    hived_fixture fixture( false /*remove_db_files*/, true /*disable_p2p*/, data_dir.path().string() );
    auto config = growing_state_file_config( data_dir.path().string(), "ROCKSDB" );
    config.emplace_back( hived_fixture::config_line_t( { "force-replay", { "" } } ) );
    fixture.postponed_init( config );
    BOOST_CHECK_EQUAL( fixture.db->head_block_num(), block_count );
    // grown by 1% after each replayed block, compounded
    BOOST_CHECK_GT( fixture.db->get_max_memory(), size_t( 1024 * 1024 * hived_fixture::shared_file_size_small ) * 125 / 100 );
    BOOST_CHECK_EQUAL( fixture.db->get_last_irreversible_block_num(), fixture.db->get_last_irreversible_object()->_irreversible_block_num );
    check_singletons_are_current( *fixture.db );
    fixture.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( singletons_follow_resize_and_undo )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing the singleton getters across a resize of the state file and the undo of the hardforks that created some singletons" );

    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    hived_fixture fixture( true /*remove_db_files*/, true /*disable_p2p*/, data_dir.path().string() );
    fixture.postponed_init( { hived_fixture::config_line_t( { "shared-file-dir", { data_dir.path().string() } } ) } );
    database& db = *fixture.db;

    // HF20 creates the RC singletons and HF26 the future witness schedule
    BOOST_REQUIRE( !db.has_hardfork( HIVE_HARDFORK_0_20 ) );
    BOOST_REQUIRE( db.find< rc_pool_object >() == nullptr );
    check_singletons_are_current( db );
    {
      auto session = db.start_undo_session();
      db.set_hardfork( HIVE_BLOCKCHAIN_VERSION.minor_v() );
      BOOST_REQUIRE( db.has_hardfork( HIVE_HARDFORK_1_26 ) );
      BOOST_REQUIRE( db.find< rc_pool_object >() != nullptr );
      BOOST_REQUIRE( db.find< witness_schedule_object >( witness_schedule_object::id_type( 1 ) ) != nullptr );
      check_singletons_are_current( db );

      // in the middle of a revision, as the growth of the state file after a block happens with pending transactions on top
      const void* mapping = db.get_segment_manager();
      db.resize( 2 * db.get_max_memory() );
      BOOST_TEST_MESSAGE( std::string( "state file mapped " ) + ( db.get_segment_manager() == mapping ? "at the same address" : "at another address" ) );
      BOOST_REQUIRE( db.has_hardfork( HIVE_HARDFORK_1_26 ) );
      check_singletons_are_current( db );

      session.undo();
    }
    BOOST_CHECK( !db.has_hardfork( HIVE_HARDFORK_0_20 ) );
    BOOST_CHECK( db.find< rc_pool_object >() == nullptr );
    BOOST_CHECK( db.find< witness_schedule_object >( witness_schedule_object::id_type( 1 ) ) == nullptr );
    check_singletons_are_current( db );
    fixture.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( autoscale_grows_a_fragmented_state_file )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing that autoscale grows the state file when its free memory is in holes smaller than the reserve" );

    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    hived_fixture fixture( true /*remove_db_files*/, true /*disable_p2p*/, data_dir.path().string() );
    fixture.postponed_init( {
      hived_fixture::config_line_t( { "shared-file-dir", { data_dir.path().string() } } ),
      hived_fixture::config_line_t( { "shared-file-full-threshold", { "9500" } } ),
      hived_fixture::config_line_t( { "shared-file-scale-rate", { "1000" } } )
    } );
    database& db = *fixture.db;

    const size_t max_mem = db.get_max_memory();
    const size_t reserve = max_mem / 20;
    db.check_free_memory( false, 0 );
    BOOST_REQUIRE_EQUAL( db.get_max_memory(), max_mem );

    // fill the segment with chunks far smaller than the reserve and free every other one
    constexpr size_t chunk_size = 64 * 1024;
    const auto base = [&db]() { return reinterpret_cast< char* >( db.get_segment_manager() ); };
    std::vector< void* > chunks;
    while( void* chunk = db.get_segment_manager()->allocate( chunk_size, std::nothrow ) )
      chunks.push_back( chunk );
    std::vector< std::ptrdiff_t > kept;
    for( size_t i = 0; i < chunks.size(); ++i )
    {
      if( i % 2 == 0 )
        kept.push_back( static_cast< char* >( chunks[ i ] ) - base() );
      else
        db.get_segment_manager()->deallocate( chunks[ i ] );
    }
    BOOST_REQUIRE_GT( db.get_free_memory(), 4 * reserve );
    BOOST_REQUIRE_LT( db.get_largest_free_block(), reserve );
    BOOST_REQUIRE( !db.has_contiguous_free_memory( reserve ) );

    db.check_free_memory( false, 0 );
    BOOST_CHECK_GT( db.get_max_memory(), max_mem );
    BOOST_CHECK( db.has_contiguous_free_memory( reserve ) );

    for( std::ptrdiff_t offset : kept )
      db.get_segment_manager()->deallocate( base() + offset );
    fixture.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( irreversible_block_num_is_readable_without_lock_during_resize )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing reads of the irreversible block number from another thread while the state file grows" );

    fc::temp_directory data_dir( hive::utilities::temp_directory_path() );
    hived_fixture fixture( true /*remove_db_files*/, true /*disable_p2p*/, data_dir.path().string() );
    fixture.postponed_init( growing_state_file_config( data_dir.path().string(), "ROCKSDB" ) );
    database& db = *fixture.db;
    witness::block_producer bp( fixture.get_chain_plugin() );
    auto init_account_priv_key = fc::ecc::private_key::regenerate( fc::sha256::hash( string( "init_key" ) ) );

    // as the p2p thread does, with no lock: Boost.Test assertions are not thread safe, so the reader only records
    std::atomic< bool > stop_reading = { false };
    std::atomic< bool > went_backwards = { false };
    std::atomic< uint64_t > reads = { 0 };
    std::thread reader( [&]()
    {
      uint32_t previous = 0;
      while( !stop_reading.load() )
      {
        const uint32_t lib = db.get_last_irreversible_block_num();
        if( lib < previous )
          went_backwards = true;
        previous = lib;
        ++reads;
      }
    } );
    const auto join_reader = fc::make_scoped_exit( [&]() { stop_reading = true; reader.join(); } );

    const uint32_t initial_lib = db.get_last_irreversible_block_num();
    int resizes = 0;
    for( int i = 0; i < 60; ++i )
    {
      const size_t size = db.get_max_memory();
      GENERATE_BLOCK( bp, db.get_slot_time( 1 ), db.get_scheduled_witness( 1 ), init_account_priv_key, database::skip_nothing );
      if( db.get_max_memory() > size )
        ++resizes;
    }

    BOOST_CHECK_GE( resizes, 50 );
    BOOST_CHECK_GT( reads.load(), 0u );
    BOOST_CHECK( !went_backwards.load() );
    BOOST_CHECK_GT( db.get_last_irreversible_block_num(), initial_lib );
    BOOST_CHECK_EQUAL( db.get_last_irreversible_block_num(), db.get_last_irreversible_object()->_irreversible_block_num );
  }
  FC_LOG_AND_RETHROW()
}

struct init_supply_database_fixture : public hived_fixture
{
  init_supply_database_fixture()
  {
    try
    {
      // This test assumes the whole initial supply sits liquid on 'initminer', so seed no initial
      // vesting here (otherwise the vested part would be missing from initminer's liquid balance).
      configuration_data.set_initial_asset_supply( HIVE_INITIAL_TEST_SUPPLY, HBD_INITIAL_TEST_SUPPLY );
      postponed_init( {
        config_line_t( { "shared-file-size", { std::to_string( 1024 * 1024 * shared_file_size_small ) } } )
      } );
      init_account_pub_key = init_account_priv_key.get_public_key();
      validate_database();
    }
    catch( const fc::exception& e )
    {
      edump( ( e.to_detail_string() ) );
      throw;
    }
  }
  virtual ~init_supply_database_fixture() {}
};

BOOST_FIXTURE_TEST_CASE( init_hive_hbd_supply, init_supply_database_fixture )
{
  try
  {
    BOOST_TEST_MESSAGE( "Testing transfer to null from initial supply" );

    // the test replicates issue #574 on HBD, for completeness it does similar checks on initial HIVE supply

    // default configuration for testnet includes some HIVE/HBD, for mainnet the value is 0 - genesis puts that supply on balance of 'initminer'
    BOOST_CHECK_EQUAL( get_hive_balance( HIVE_INIT_MINER_NAME ).amount.value, HIVE_INIT_SUPPLY );
    BOOST_CHECK_EQUAL( get_hbd_balance( HIVE_INIT_MINER_NAME ).amount.value, HIVE_HBD_INIT_SUPPLY );
    // current HBD supply as well as virtual supply must include those values
    const auto& dgpo = db->get_dynamic_global_properties();
    BOOST_CHECK_EQUAL( dgpo.get_current_supply().amount.value, HIVE_INIT_SUPPLY );
    BOOST_CHECK_EQUAL( dgpo.get_current_hbd_supply().amount.value, HIVE_HBD_INIT_SUPPLY );
    BOOST_CHECK_EQUAL( dgpo.get_virtual_supply().amount.value, HIVE_INIT_SUPPLY + HIVE_HBD_INIT_SUPPLY ); //initial HIVE price is 1-1 with HBD

    // 'null' account balances are cleared only starting at HF14 and supply checks, that were the assertion
    // raised as result of the, bug are performed since HF20
    generate_block();
    db->set_hardfork( HIVE_NUM_HARDFORKS );
    generate_block();

    fund( HIVE_NULL_ACCOUNT, HIVE_asset( 100'000 ) );
    fund( HIVE_NULL_ACCOUNT, HBD_asset( 100'000 ) );

    generate_block(); // the bug caused assertion during reapplication of block containing HBD transfer to 'null'

    BOOST_CHECK_EQUAL( get_hive_balance( HIVE_INIT_MINER_NAME ).amount.value, HIVE_INIT_SUPPLY - 100'000);
    BOOST_CHECK_EQUAL( get_hbd_balance( HIVE_INIT_MINER_NAME ).amount.value, HIVE_HBD_INIT_SUPPLY - 100'000 );
    // application of block burns HIVE/HBD on 'null' balances but block production adds inflation to
    // HIVE and HBD global balances (HBD goes to treasury)
    BOOST_CHECK_GT( dgpo.get_current_supply().amount.value, HIVE_INIT_SUPPLY - 100'000 );
    BOOST_CHECK_GT( dgpo.get_current_hbd_supply().amount.value, HIVE_HBD_INIT_SUPPLY - 100'000 );
    BOOST_CHECK_GT( dgpo.get_virtual_supply().amount.value, HIVE_INIT_SUPPLY + HIVE_HBD_INIT_SUPPLY - 200'000 );

    validate_database(); // fix for the bug included change in validate_invariants() called here
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_SUITE_END()
#endif
