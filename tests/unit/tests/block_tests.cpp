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

  /// A block on @p previous by @p witness at @p timestamp, signed with @p key, whose transactions (never applied) take
  /// about @p bytes
  std::shared_ptr<full_block_type> padded_block_on( const block_id_type& previous, const std::string& witness,
    fc::time_point_sec timestamp, const fc::ecc::private_key& key, size_t bytes )
  {
    std::vector< std::shared_ptr<full_transaction_type> > transactions;
    for( size_t added = 0; added < bytes; )
    {
      custom_operation padding;
      padding.required_auths.insert( HIVE_INIT_MINER_NAME );
      padding.id = static_cast< uint16_t >( transactions.size() );
      padding.data.resize( std::min< size_t >( bytes - added, 60000 ), 'x' );
      added += padding.data.size();
      signed_transaction trx;
      trx.operations.push_back( padding );
      trx.set_expiration( timestamp + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
      transactions.push_back( full_transaction_type::create_from_signed_transaction( trx, hive::protocol::pack_type::hf26, false ) );
    }
    block_header header;
    header.previous = previous;
    header.witness = witness;
    header.timestamp = timestamp;
    return full_block_type::create_from_block_header_and_transactions( header, transactions, &key );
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

/// With the unchecked blocks at their bound in all (MAX_UNCHECKED_BLOCKS), a new unchecked block and then its child
/// are stored: each takes the place of the oldest unchecked block no stored block builds on. A block something builds
/// on stays while it does, and the parent of the new block stays. With the unchecked blocks of a height at their bound
/// (MAX_UNCHECKED_BLOCKS_PER_HEIGHT), a new one there takes the place of the oldest of them.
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
    BOOST_CHECK( known( built_on ) );
    BOOST_CHECK( known( filler.front() ) );

    const auto child = empty_block_on( needed->get_block_id(), "child" );
    push_unchecked( child );
    BOOST_CHECK( known( needed ) );
    BOOST_CHECK( !known( built_on ) );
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

/// An unchecked block of a sync, on a stored parent, is held by the connection that delivered it to the byte budget of
/// such blocks, and to MAX_UNCHECKED_BLOCKS_PER_HEIGHT among that connection's blocks, instead of the bounds of the
/// other unchecked blocks: a branch of more than MAX_UNCHECKED_BLOCKS of them is stored whole, linked, while the same
/// blocks stored live are held to those bounds. None of them counts as a block of the witness it names. Past the budget
/// a sync block of the only connection holding any is not stored (sync_block_refused_exception), and nothing stored is
/// removed for it; the room comes back as stored blocks are checked, removed with their branch or fall out of the fork
/// database's window. An unchecked sync block whose parent is not stored, or whose connection holds as many blocks at
/// its height as it may, is not stored either.
BOOST_AUTO_TEST_CASE( fork_database_holds_sync_blocks_to_their_budget )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    while( main_branch.size() < 150 )
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
    // a branch on the root, longer than MAX_UNCHECKED_BLOCKS and than the main branch
    std::vector< std::shared_ptr<full_block_type> > side_branch;
    for( block_id_type previous = root->get_block_id(); side_branch.size() < 200; previous = side_branch.back()->get_block_id() )
      side_branch.push_back( empty_block_on( previous, "syncproducer" ) );
    BOOST_REQUIRE_GT( side_branch.size(), fork_database::MAX_UNCHECKED_BLOCKS );
    // the connection that delivers it
    const uint64_t peer = 1;
    const auto set_up = [&]( fork_database& fork_db )
    {
      fork_db.start_block( root );
      for( size_t i = 1; i < main_branch.size(); ++i )
        fork_db.push_block( main_branch[ i ] );
    };
    const auto bytes_of = [&]( size_t first, size_t end )
    {
      uint64_t bytes = 0;
      for( size_t i = first; i < end; ++i )
        bytes += side_branch[ i ]->get_uncompressed_block_size();
      return bytes;
    };
    // the bytes of the side blocks stored linked and unchecked
    const auto held_bytes = [&]( const fork_database& fork_db )
    {
      uint64_t bytes = 0;
      for( const auto& block : side_branch )
        if( fork_db.fetch_block( block->get_block_id(), true ) && fork_db.is_unchecked_block( block->get_block_id() ) )
          bytes += block->get_uncompressed_block_size();
      return bytes;
    };

    {
      fork_database fork_db;
      set_up( fork_db );
      for( const auto& block : side_branch )
      {
        // the blocks above the first one dropped don't link
        try
        {
          fork_db.push_block( block, true );
        }
        catch( const unlinkable_block_exception& )
        {
        }
      }
      for( size_t i = 0; i < side_branch.size(); ++i )
        BOOST_CHECK_EQUAL( (bool)fork_db.fetch_block( side_branch[ i ]->get_block_id(), true ), i < fork_database::MAX_UNCHECKED_BLOCKS );
      BOOST_CHECK( fork_db.head()->get_block_id() == main_branch.back()->get_block_id() );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), 0u );
    }

    {
      fork_database fork_db;
      set_up( fork_db );
      for( const auto& block : side_branch )
      {
        BOOST_REQUIRE( fork_db.push_block( block, true, peer ) );
        BOOST_REQUIRE( fork_db.is_unchecked_block( block->get_block_id() ) );
      }
      BOOST_CHECK( fork_db.head()->get_block_id() == side_branch.back()->get_block_id() );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 0, side_branch.size() ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( peer ), fork_db.get_sync_block_bytes() );
      BOOST_CHECK_EQUAL( held_bytes( fork_db ), fork_db.get_sync_block_bytes() );
      const auto last_block_by_witness = fork_db.get_last_block_generated_by_each_witness();
      BOOST_CHECK( last_block_by_witness.find( "syncproducer" ) == last_block_by_witness.end() );
      BOOST_CHECK( last_block_by_witness.at( HIVE_INIT_MINER_NAME ) == main_branch.back()->get_block_id() );

      // a height with a block of the branch takes MAX_UNCHECKED_BLOCKS_PER_HEIGHT - 1 more of the same connection,
      // whatever the other unchecked blocks there; one more is not stored
      const auto capped = empty_block_on( main_branch[ 8 ]->get_block_id(), "capped" );
      fork_db.push_block( capped, true );
      BOOST_REQUIRE( fork_db.is_unchecked_block( capped->get_block_id() ) );
      std::vector< std::shared_ptr<full_block_type> > siblings;
      for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
        siblings.push_back( empty_block_on( main_branch[ 8 ]->get_block_id(), "sibling" + std::to_string( i ) ) );
      for( size_t i = 0; i + 1 < siblings.size(); ++i )
        BOOST_CHECK( fork_db.push_block( siblings[ i ], true, peer ) );
      BOOST_CHECK_THROW( fork_db.push_block( siblings.back(), true, peer ), sync_block_refused_exception );
      BOOST_CHECK( !fork_db.is_known_block( siblings.back()->get_block_id() ) );
      BOOST_CHECK( fork_db.is_known_block( capped->get_block_id() ) );
    }

    {
      fork_database fork_db;
      set_up( fork_db );
      const uint64_t budget = bytes_of( 0, 50 );
      fork_db.set_sync_block_budget( budget );
      for( size_t i = 0; i < 60; ++i )
      {
        // from block 50 on, the first for the budget, the others as their parent is not stored
        if( i < 50 )
          BOOST_CHECK( fork_db.push_block( side_branch[ i ], true, peer ) );
        else
          BOOST_CHECK_THROW( fork_db.push_block( side_branch[ i ], true, peer ), sync_block_refused_exception );
        BOOST_CHECK_LE( fork_db.get_sync_block_bytes(), budget );
      }
      for( size_t i = 0; i < 60; ++i )
        BOOST_CHECK_EQUAL( fork_db.is_known_block( side_branch[ i ]->get_block_id() ), i < 50 );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), budget );
      BOOST_CHECK( fork_db.head()->get_block_id() == main_branch.back()->get_block_id() );

      // a block checked as it is applied leaves the budget, and the next block then fits
      BOOST_REQUIRE( fork_db.mark_checked( side_branch[ 0 ]->get_block_id() ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 1, 50 ) );
      BOOST_REQUIRE( fork_db.push_block( side_branch[ 50 ], true, peer ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 1, 51 ) );
      BOOST_CHECK_EQUAL( held_bytes( fork_db ), fork_db.get_sync_block_bytes() );
      // the block above the one not stored arrives before it: not stored, the budget left alone
      BOOST_CHECK_THROW( fork_db.push_block( side_branch[ 52 ], true, peer ), sync_block_refused_exception );
      BOOST_CHECK( !fork_db.is_known_block( side_branch[ 52 ]->get_block_id() ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 1, 51 ) );

      fork_db.discard_branch( side_branch[ 40 ]->get_block_id(), fork_db.fetch_block( main_branch.back()->get_block_id() ), false );
      BOOST_CHECK( !fork_db.is_known_block( side_branch[ 50 ]->get_block_id() ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 1, 40 ) );
      BOOST_CHECK_EQUAL( held_bytes( fork_db ), fork_db.get_sync_block_bytes() );

      // the window ends below block #21 (#2 to #20 of the side branch go)
      fork_db.set_max_size( main_branch.size() - 20 );
      BOOST_CHECK( !fork_db.is_known_block( side_branch[ 18 ]->get_block_id() ) );
      BOOST_CHECK( fork_db.is_known_block( side_branch[ 19 ]->get_block_id() ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 19, 40 ) );
      BOOST_CHECK_EQUAL( held_bytes( fork_db ), fork_db.get_sync_block_bytes() );

      fork_db.remove( side_branch[ 39 ]->get_block_id() );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( 19, 39 ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( peer ), fork_db.get_sync_block_bytes() );
      fork_db.reset();
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), 0u );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( peer ), 0u );
    }
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// Each connection holds the unchecked sync blocks it delivered apart from the others': MAX_UNCHECKED_BLOCKS_PER_HEIGHT
/// applies among its own blocks only, so a connection holding that many branches at the heights of another connection's
/// branch doesn't keep that branch out, while its own next branch there is refused (sync_block_refused_exception).
/// discard_sync_blocks() removes what one connection holds, and nothing of the others' but what builds on it: a block
/// another connection's block builds on stays, held by that connection from then on, and so does a block of the head's
/// branch.
BOOST_AUTO_TEST_CASE( fork_database_holds_sync_blocks_of_each_connection_apart )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    while( main_branch.size() < 150 )
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
    const auto branch_on_root = [&]( const std::string& producer, size_t length )
    {
      std::vector< std::shared_ptr<full_block_type> > branch;
      for( block_id_type previous = root->get_block_id(); branch.size() < length; previous = branch.back()->get_block_id() )
        branch.push_back( empty_block_on( previous, producer ) );
      return branch;
    };
    const auto bytes_of = []( const std::vector< std::shared_ptr<full_block_type> >& blocks )
    {
      uint64_t bytes = 0;
      for( const auto& block : blocks )
        bytes += block->get_uncompressed_block_size();
      return bytes;
    };
    fork_database fork_db;
    fork_db.start_block( root );
    for( size_t i = 1; i < main_branch.size(); ++i )
      fork_db.push_block( main_branch[ i ] );
    const auto known = [&]( const std::vector< std::shared_ptr<full_block_type> >& blocks, bool expected )
    {
      for( const auto& block : blocks )
        if( fork_db.is_known_block( block->get_block_id() ) != expected )
          return false;
      return true;
    };
    const uint64_t many_branches_peer = 1;
    const uint64_t one_branch_peer = 2;
    const uint64_t continuing_peer = 3;

    // branches at or below the head, which a switch never needs
    std::vector< std::shared_ptr<full_block_type> > many_branches;
    for( uint32_t b = 0; b < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++b )
      for( const auto& block : branch_on_root( "branch" + std::to_string( b ), 100 ) )
      {
        BOOST_REQUIRE( fork_db.push_block( block, true, many_branches_peer ) );
        many_branches.push_back( block );
      }
    const auto one_more = branch_on_root( "onemore", 1 );
    BOOST_CHECK_THROW( fork_db.push_block( one_more.front(), true, many_branches_peer ), sync_block_refused_exception );
    BOOST_CHECK( known( one_more, false ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( many_branches_peer ), bytes_of( many_branches ) );

    const auto one_branch = branch_on_root( "onebranch", 120 );
    for( const auto& block : one_branch )
      BOOST_REQUIRE( fork_db.push_block( block, true, one_branch_peer ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( one_branch_peer ), bytes_of( one_branch ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( many_branches ) + bytes_of( one_branch ) );

    fork_db.discard_sync_blocks( many_branches_peer );
    BOOST_CHECK( known( many_branches, false ) );
    BOOST_CHECK( known( one_branch, true ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( many_branches_peer ), 0u );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( one_branch ) );

    // one connection delivered the lower part of a branch, another one the rest
    const auto continued = branch_on_root( "continued", 40 );
    const std::vector< std::shared_ptr<full_block_type> > lower_part( continued.begin(), continued.begin() + 20 );
    for( size_t i = 0; i < continued.size(); ++i )
      BOOST_REQUIRE( fork_db.push_block( continued[ i ], true, i < lower_part.size() ? one_branch_peer : continuing_peer ) );
    fork_db.discard_sync_blocks( one_branch_peer );
    BOOST_CHECK( known( one_branch, false ) );
    BOOST_CHECK( known( continued, true ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( one_branch_peer ), 0u );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( continuing_peer ), bytes_of( continued ) );
    fork_db.discard_sync_blocks( continuing_peer );
    BOOST_CHECK( known( continued, false ) );
    BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), 0u );

    // longer than the main branch, so its tip is the head of the fork database
    const auto longer = branch_on_root( "longer", 160 );
    for( const auto& block : longer )
      BOOST_REQUIRE( fork_db.push_block( block, true, one_branch_peer ) );
    BOOST_REQUIRE( fork_db.head()->get_block_id() == longer.back()->get_block_id() );
    fork_db.discard_sync_blocks( one_branch_peer );
    BOOST_CHECK( known( longer, true ) );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

/// The blocks one connection holds take at most its share of the budget of unchecked sync blocks: the budget divided by
/// the number of connections holding any, its own counted, but not less than MIN_SYNC_BLOCK_SHARE; past it a block is
/// refused (sync_block_refused_exception) though the budget has room. With the budget full, a connection holding more
/// than its share has its blocks removed for a block of a connection within its share; with none over its share, the
/// connection whose highest block is the lowest, below the height the new block takes its own connection to; with none
/// such, the block is refused.
BOOST_AUTO_TEST_CASE( fork_database_shares_sync_block_budget_among_connections )
{
  try {
    const auto root = empty_block_on( block_id_type(), HIVE_INIT_MINER_NAME );
    std::vector< std::shared_ptr<full_block_type> > main_branch{ root };
    while( main_branch.size() < 20 )
      main_branch.push_back( empty_block_on( main_branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
    const fc::ecc::private_key key = database_fixture::generate_private_key( "padding" );
    const uint64_t share = fork_database::MIN_SYNC_BLOCK_SHARE;
    const auto padded_branch = [&]( const std::string& producer, size_t length, size_t bytes )
    {
      std::vector< std::shared_ptr<full_block_type> > branch;
      for( block_id_type previous = root->get_block_id(); branch.size() < length; previous = branch.back()->get_block_id() )
        branch.push_back( padded_block_on( previous, producer, fc::time_point_sec( HIVE_BLOCK_INTERVAL * ( branch.size() + 1 ) ),
                                           key, bytes ) );
      return branch;
    };
    const auto bytes_of = []( const std::vector< std::shared_ptr<full_block_type> >& blocks )
    {
      uint64_t bytes = 0;
      for( const auto& block : blocks )
        bytes += block->get_uncompressed_block_size();
      return bytes;
    };
    const auto set_up = [&]( fork_database& fork_db, uint64_t budget )
    {
      fork_db.start_block( root );
      for( size_t i = 1; i < main_branch.size(); ++i )
        fork_db.push_block( main_branch[ i ] );
      fork_db.set_sync_block_budget( budget );
    };
    const auto known = [&]( const fork_database& fork_db, const std::vector< std::shared_ptr<full_block_type> >& blocks,
                            bool expected )
    {
      for( const auto& block : blocks )
        if( fork_db.is_known_block( block->get_block_id() ) != expected )
          return false;
      return true;
    };

    {
      // the only connection holding blocks may hold the whole budget, until a second one comes
      fork_database fork_db;
      set_up( fork_db, 2 * share );
      const auto first = padded_branch( "first", 7, share / 4 );
      for( const auto& block : first )
        BOOST_REQUIRE( fork_db.push_block( block, true, 1 ) );
      BOOST_REQUIRE_GT( fork_db.get_sync_block_bytes_of( 1 ), share );
      const auto second = padded_branch( "second", 3, share / 3 );
      BOOST_REQUIRE_GT( fork_db.get_sync_block_bytes() + second[ 0 ]->get_uncompressed_block_size(), 2 * share );
      BOOST_REQUIRE( fork_db.push_block( second[ 0 ], true, 2 ) );
      BOOST_CHECK( known( fork_db, first, false ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), bytes_of( { second[ 0 ] } ) );

      const auto third = padded_branch( "third", 1, 1000 );
      BOOST_REQUIRE( fork_db.push_block( third[ 0 ], true, 3 ) );
      BOOST_REQUIRE( fork_db.push_block( second[ 1 ], true, 2 ) );
      BOOST_REQUIRE_GT( bytes_of( second ), share );
      BOOST_CHECK_THROW( fork_db.push_block( second[ 2 ], true, 2 ), sync_block_refused_exception );
      BOOST_CHECK( known( fork_db, { second[ 2 ] }, false ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes_of( 2 ), bytes_of( { second[ 0 ], second[ 1 ] } ) );
    }

    {
      // every connection's share is the whole budget, so none is ever over its share
      fork_database fork_db;
      set_up( fork_db, share );
      const auto low = padded_branch( "low", 2, share / 3 );
      for( const auto& block : low )
        BOOST_REQUIRE( fork_db.push_block( block, true, 1 ) );
      // as low as the lowest block held
      const auto as_low = padded_branch( "aslow", 1, share / 2 );
      BOOST_REQUIRE_GT( fork_db.get_sync_block_bytes() + as_low[ 0 ]->get_uncompressed_block_size(), share );
      BOOST_CHECK_THROW( fork_db.push_block( as_low[ 0 ], true, 3 ), sync_block_refused_exception );
      BOOST_CHECK( known( fork_db, low, true ) );

      const auto high = padded_branch( "high", 12, share / 12 );
      size_t stored = 0;
      while( fork_db.get_sync_block_bytes() + high[ stored ]->get_uncompressed_block_size() <= share )
        BOOST_REQUIRE( fork_db.push_block( high[ stored++ ], true, 2 ) );
      BOOST_REQUIRE_GT( high[ stored ]->get_block_num(), low.back()->get_block_num() );
      BOOST_REQUIRE( fork_db.push_block( high[ stored ], true, 2 ) );
      BOOST_CHECK( known( fork_db, low, false ) );
      BOOST_CHECK( known( fork_db, { high.begin(), high.begin() + stored + 1 }, true ) );
      BOOST_CHECK_EQUAL( fork_db.get_sync_block_bytes(), fork_db.get_sync_block_bytes_of( 2 ) );
    }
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
        // a state head above every block keeps them all in the fork database without applying any
        existing_block_flow_control block_ctrl( block );
        writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), block_id_type(),
                           database::skip_merkle_check, nullptr, nullptr );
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
  /// for each of @p producers, puts a block at the head's height on top of #64 into the fork database (the producer
  /// names don't matter, the blocks are never applied); they are returned in that order.
  std::vector< std::shared_ptr<full_block_type> > set_up_irreversible_head( clean_database_fixture& fixture,
    const fc::ecc::private_key& key, const std::vector< std::string >& producers = {} )
  {
    database& db = *fixture.db;
    fixture.generate_blocks( 63 );
    BOOST_REQUIRE_EQUAL( db.head_block_num(), 65u );
    BOOST_REQUIRE_LT( db.get_last_irreversible_block_num(), 64u );

    const block_id_type block_64_id = fixture.get_block_reader().get_block_by_number( 64 )->get_block_id();
    std::vector< std::shared_ptr<full_block_type> > siblings;
    for( const std::string& producer : producers )
    {
      siblings.push_back( empty_block_on( block_64_id, producer ) );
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
/// block was kept unchecked, so the block that completed the branch is refused, without an exception.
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

    // the empty blocks have no timestamp, so the first one fails its header check
    const auto bad_block = empty_block_on( fixture1.get_block_reader().get_block_by_number( 65 )->get_block_id(), HIVE_INIT_MINER_NAME );
    const auto branch_tip = empty_block_on( bad_block->get_block_id(), HIVE_INIT_MINER_NAME );
    BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
    BOOST_REQUIRE( chain_plugin1.is_unchecked_block( bad_block->get_block_id() ) );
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

    const auto bad_block = empty_block_on( fixture1.get_block_reader().get_block_by_number( 65 )->get_block_id(), HIVE_INIT_MINER_NAME );
    BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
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
    const auto siblings = set_up_irreversible_head( fixture1, init_account_priv_key, { "producera", "producerb" } );
    const chain_position before( db1, fixture1.get_block_reader() );

    for( const auto& sibling : siblings )
    {
      const auto branch_tip = empty_block_on( sibling->get_block_id(), HIVE_INIT_MINER_NAME );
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
    const auto siblings = set_up_irreversible_head( fixture1, init_account_priv_key, { "producera", "producerb" } );

    // a witness's approval counts only if it is for a higher block than the one before, so each attempt is a
    // block higher
    for( const auto& sibling : siblings )
    {
      fixture1.generate_block();
      BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
      const chain_position before( db1, fixture1.get_block_reader() );

      // as long as the head, so it is stored without a switch
      std::vector< std::shared_ptr<full_block_type> > branch{ sibling };
      while( branch.back()->get_block_num() < db1.head_block_num() )
      {
        branch.push_back( empty_block_on( branch.back()->get_block_id(), HIVE_INIT_MINER_NAME ) );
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
/// is shorter than the original one. The failed block was kept unchecked and is above the pushed block, which
/// stays applied: the push succeeds, without an exception.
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
    const auto bad_block = empty_block_on( good_block->get_block_id(), HIVE_INIT_MINER_NAME );
    const auto branch_tip = empty_block_on( bad_block->get_block_id(), HIVE_INIT_MINER_NAME );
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
        db.set_hardfork( 26 );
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
      recording_block_flow_control< sync_block_flow_control > block_ctrl( mismatched.front(), database::skip_nothing, 1 );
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

    // signed with a key its witness doesn't have, so applying it fails
    const auto failing = signed_block_on( head->get_block_header().previous, head->get_block_header().witness, head_time,
                                          fc::ecc::private_key::generate() );
    const auto child = signed_block_on( failing->get_block_id(), "nobody", head_time + HIVE_BLOCK_INTERVAL,
                                        fixture1.init_account_priv_key );
    const auto sibling = signed_block_on( failing->get_block_id(), "nobody", head_time + 2 * HIVE_BLOCK_INTERVAL,
                                          fixture1.init_account_priv_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, child ), unlinkable_block_exception );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, sibling ), unlinkable_block_exception );
    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin1, failing ), fc::exception );
    BOOST_CHECK( db1.head_block_id() == head_id );
    BOOST_CHECK( fixture1.get_block_reader().head_block_id() == head_id );

    const auto later = signed_block_on( sibling->get_block_id(), "nobody", head_time + 3 * HIVE_BLOCK_INTERVAL,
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

/// A block on another branch counts and is relayed as before when signed with the key a witness of the schedule has
/// now; otherwise (a witness out of the schedule with its own key, another key, a name no witness has) it is kept
/// unchecked: stored and served, without a notification of a finished push or the pending transactions applied
/// again. At most MAX_UNCHECKED_BLOCKS_PER_HEIGHT of them are kept at one height, among the blocks that link and the
/// ones that don't alike: one more takes the place of the oldest one, which nothing builds on, without an exception.
BOOST_AUTO_TEST_CASE( fork_blocks_kept_unchecked_unless_signed_by_scheduled_witness )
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
    const std::string scheduled = wso.current_shuffled_witnesses[ 0 ];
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

    const std::vector< std::shared_ptr<full_block_type> > unchecked = {
      signed_block_on( fork_parent, "alice", fork_time, alice_key ),
      signed_block_on( fork_parent, scheduled, fork_time, alice_key ),
      signed_block_on( fork_parent, "nobody", fork_time, fixture1.init_account_priv_key ) };
    for( const auto& block : unchecked )
    {
      recording_block_flow_control< existing_block_flow_control > block_ctrl( block );
      BOOST_CHECK_NO_THROW( BOOST_CHECK( !chain_plugin1.push_block( block_ctrl ) ) );
      BOOST_CHECK( block_ctrl.kept_unchecked() );
      BOOST_CHECK( !block_ctrl.refused() );
      BOOST_CHECK( !block_ctrl.pending_reapplied );
      BOOST_CHECK( chain_plugin1.is_unchecked_block( block->get_block_id() ) );
      const auto served = fixture1.get_block_reader().fetch_block_by_id( block->get_block_id() );
      BOOST_CHECK( served && served->get_block_id() == block->get_block_id() );
    }
    BOOST_CHECK_EQUAL( finished.count, 1u );
    BOOST_CHECK( db1.head_block_id() == head->get_block_id() );

    // more of them at that height, linked, and as many on a parent that isn't stored: the last ones stay
    const block_id_type missing_parent = signed_block_on( head->get_block_id(), scheduled, fork_time + HIVE_BLOCK_INTERVAL,
                                                          alice_key )->get_block_id();
    for( const block_id_type& parent : { fork_parent, missing_parent } )
    {
      std::vector< std::shared_ptr<full_block_type> > stored = parent == fork_parent ? unchecked : std::vector< std::shared_ptr<full_block_type> >();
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
        // one that doesn't link is reported with the exception
        if( parent == fork_parent )
          BOOST_CHECK( block_ctrl.kept_unchecked() );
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

/// Unchecked blocks are no votes: a branch of six of them on top of a block, naming six witnesses of the schedule,
/// doesn't make the block irreversible, while the same branch signed with those witnesses' keys does.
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
    for( const bool signed_by_witnesses : { false, true } )
    {
      const fc::ecc::private_key key = signed_by_witnesses ? init_account_priv_key : fc::ecc::private_key::generate();
      sync_block_writer writer( *block_storage, *db, theApp );
      std::vector< std::shared_ptr< full_block_type > > blocks = { root, voted };
      for( uint32_t i = 0; i < 6; ++i )
        blocks.push_back( signed_block_on( blocks.back()->get_block_id(), scheduled_witnesses[ i ]->owner,
                                           fc::time_point_sec( 9 + 3 * i ), key ) );
      for( const auto& block : blocks )
      {
        // a state head above every block keeps them all in the fork database without applying any
        existing_block_flow_control block_ctrl( block );
        writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), block_id_type(),
                           database::skip_merkle_check, nullptr, nullptr );
        BOOST_REQUIRE( block_ctrl.ignored() );
        if( block->get_block_num() > 2 )
          BOOST_CHECK_EQUAL( writer.is_unchecked_block( block->get_block_id() ), !signed_by_witnesses );
      }

      const auto result = writer.find_new_last_irreversible_block( scheduled_witnesses, fast_confirmations, witnesses_required, 1 );
      if( signed_by_witnesses )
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

          // a branch up to the head's height, from the block @p depth below the block made irreversible next
          std::vector< std::shared_ptr<full_block_type> > branch{
            fixture1.get_block_reader().get_block_by_number( 65 - depth ) };
          while( branch.back()->get_block_num() < 65 )
          {
            branch.push_back( empty_block_on( branch.back()->get_block_id(), "nobody" ) );
            BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, branch.back() ) );
          }
          branch.erase( branch.begin() );
          approve_block( fixture1, db1, fixture1.get_block_reader().get_block_by_number( 65 ), init_account_priv_key );
          BOOST_REQUIRE_EQUAL( db1.get_last_irreversible_block_num(), 65u );
          // the fork database starts at the last irreversible block now
          BOOST_REQUIRE( !fixture1.get_block_reader().is_known_block( branch.front()->get_block_id() ) );
          BOOST_REQUIRE( fixture1.get_block_reader().is_known_block( branch.back()->get_block_id() ) );

          if( by_approval )
          {
            fixture1.generate_block();
            branch.push_back( empty_block_on( branch.back()->get_block_id(), "nobody" ) );
            BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, branch.back() ) );
            const chain_position before( db1, fixture1.get_block_reader() );
            BOOST_CHECK_NO_THROW( approve_block( fixture1, db1, branch.back(), init_account_priv_key ) );
            before.check_same( db1, fixture1.get_block_reader() );
          }
          else
          {
            const chain_position before( db1, fixture1.get_block_reader() );
            branch.push_back( empty_block_on( branch.back()->get_block_id(), "nobody" ) );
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
/// node on either branch keeps the other one's block of that witness unchecked (on the branch without the change, the
/// block signed with the new key; on the one with it, the block signed with the old key), and the other blocks as
/// before. When the other branch gets longer, the node switches to it; the unchecked block is checked as it is
/// applied, and handed over to be relayed (the pushed block is relayed by whoever pushed it). The node ends on the
/// longer branch. When the switch fails, at a block kept unchecked above it, after the unchecked block was applied
/// and the node goes back to its branch, the switch is refused without an exception and the block is not handed
/// over; when the branch gets longer, the switch to it succeeds and hands the block over, once.
BOOST_AUTO_TEST_CASE( unchecked_blocks_checked_and_released_by_fork_switch )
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
                                  const std::shared_ptr<full_block_type>& expected_unchecked )
        {
          for( const auto& block : blocks )
          {
            existing_block_flow_control block_ctrl( block );
            BOOST_CHECK_NO_THROW( chain.push_block( block_ctrl ) );
            if( block_ctrl.forked() )
              break;
            BOOST_CHECK_EQUAL( block_ctrl.kept_unchecked(), block == expected_unchecked );
            BOOST_CHECK_EQUAL( chain.is_unchecked_block( block->get_block_id() ), block == expected_unchecked );
          }
        };
        deliver( chain_plugin1, with_change, with_change[ 1 ] );

        if( expected == outcome::switch_fails )
        {
          // the empty blocks have no timestamp, so the first one fails its header check
          const auto bad_block = empty_block_on( with_change.back()->get_block_id(), "nobody" );
          const auto branch_tip = empty_block_on( bad_block->get_block_id(), "nobody" );
          BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, bad_block ) );
          BOOST_REQUIRE( chain_plugin1.is_unchecked_block( bad_block->get_block_id() ) );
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
          BOOST_CHECK( released1.ids == std::vector< block_id_type >{ with_change[ 1 ]->get_block_id() } );
        }
        else
        {
          deliver( chain_plugin2, without_change, without_change[ 2 ] );

          const bool changed_branch_longer = expected == outcome::branch_with_change_wins;
          hive::plugins::chain::chain_plugin& switched = changed_branch_longer ? chain_plugin1 : chain_plugin2;
          database& switched_db = changed_branch_longer ? db1 : db2;
          const auto& longer = changed_branch_longer ? with_change : without_change;
          const auto& unchecked_block = changed_branch_longer ? with_change[ 1 ] : without_change[ 2 ];
          BOOST_CHECK( switched_db.head_block_id() == longer.back()->get_block_id() );
          BOOST_CHECK( !switched.is_unchecked_block( unchecked_block->get_block_id() ) );
          const released_blocks& released = changed_branch_longer ? released1 : released2;
          const released_blocks& not_switched = changed_branch_longer ? released2 : released1;
          BOOST_CHECK( released.ids == std::vector< block_id_type >{ unchecked_block->get_block_id() } );
          BOOST_CHECK( not_switched.ids.empty() );
          database& other_db = changed_branch_longer ? db2 : db1;
          BOOST_CHECK( other_db.head_block_id() == longer.back()->get_block_id() );
        }
      }
  }
  FC_LOG_AND_RETHROW()
}

/// A pushed block kept unchecked links unchecked blocks stored before it and makes the node switch to their branch.
/// It applies, the block above it fails, and the node switches back, so the pushed block is refused and not
/// released. It stays stored, and when a later switch applies it again it is released, once.
BOOST_AUTO_TEST_CASE( pushed_block_of_reverted_fork_switch_released_by_later_switch )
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
    // the empty blocks have no timestamp, so the first one fails its header check
    const auto bad_block = empty_block_on( pushed->get_block_id(), "nobody" );
    const auto branch_tip = empty_block_on( bad_block->get_block_id(), "nobody" );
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
    BOOST_CHECK( released1.ids == std::vector< block_id_type >{ pushed->get_block_id() } );
    PUSH_BLOCK( chain_plugin1, produce2( 1 ) );
    BOOST_CHECK( released1.ids == std::vector< block_id_type >{ pushed->get_block_id() } );
  }
  FC_LOG_AND_RETHROW()
}

/// A block that fails to apply only on this node (a plugin fails) is removed, but not as one that can never be
/// applied: a block built on it is reported unlinkable as any block whose parent isn't stored, not refused, and once
/// the failed block is pushed again and applies, the block built on it links and applies too. A block built on a block
/// removed because its producer signature doesn't match is still refused.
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
    // signed with a key its witness doesn't have, so applying it fails
    const auto mismatched = signed_block_on( head->get_block_header().previous, head->get_block_header().witness, head_time,
                                             fc::ecc::private_key::generate() );
    const auto child = signed_block_on( mismatched->get_block_id(), "nobody", head_time + HIVE_BLOCK_INTERVAL,
                                        fixture1.init_account_priv_key );
    BOOST_REQUIRE_THROW( PUSH_BLOCK( chain_plugin1, child ), unlinkable_block_exception );
    BOOST_CHECK_THROW( PUSH_BLOCK( chain_plugin1, mismatched ), fc::exception );
    BOOST_CHECK( db1.head_block_id() == head->get_block_id() );
    const auto later = signed_block_on( mismatched->get_block_id(), "nobody", head_time + 2 * HIVE_BLOCK_INTERVAL,
                                        fixture1.init_account_priv_key );
    existing_block_flow_control block_ctrl( later );
    BOOST_CHECK_NO_THROW( chain_plugin1.push_block( block_ctrl ) );
    BOOST_CHECK( block_ctrl.refused() );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( later->get_block_id() ) );
  }
  FC_LOG_AND_RETHROW()
}

/// A witness changes its signing key on one branch only and produces a block with the new key there, which a node on
/// the other branch keeps unchecked. With the unchecked blocks at that block's height at their bound, none of them
/// built on, the block takes the place of the oldest of them, the block built on it links to it, and the node
/// switches to that branch when it gets longer.
BOOST_AUTO_TEST_CASE( unchecked_block_of_winning_branch_stored_at_full_height )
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
    // the bound of unchecked blocks at the height of the block signed with the new key, by a name no witness has
    std::vector< std::shared_ptr<full_block_type> > filler;
    for( uint32_t i = 0; i < fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++i )
    {
      filler.push_back( signed_block_on( with_change[ 0 ]->get_block_id(), "nobody",
                                         unchecked->get_block_header().timestamp + i, init_key ) );
      BOOST_REQUIRE( !PUSH_BLOCK( chain_plugin1, filler.back() ) );
      BOOST_REQUIRE( chain_plugin1.is_unchecked_block( filler.back()->get_block_id() ) );
    }

    {
      existing_block_flow_control block_ctrl( unchecked );
      BOOST_CHECK_NO_THROW( chain_plugin1.push_block( block_ctrl ) );
      BOOST_CHECK( block_ctrl.kept_unchecked() );
    }
    BOOST_REQUIRE( chain_plugin1.is_unchecked_block( unchecked->get_block_id() ) );
    BOOST_CHECK( !fixture1.get_block_reader().is_known_block( filler.front()->get_block_id() ) );
    for( size_t i = 1; i < filler.size(); ++i )
      BOOST_CHECK( fixture1.get_block_reader().is_known_block( filler[ i ]->get_block_id() ) );
    BOOST_CHECK( db1.head_block_id() == db1_head );

    for( size_t i = 2; i < with_change.size(); ++i )
      BOOST_CHECK_NO_THROW( PUSH_BLOCK( chain_plugin1, with_change[ i ] ) );
    BOOST_CHECK( db1.head_block_id() == with_change.back()->get_block_id() );
    BOOST_CHECK( !chain_plugin1.is_unchecked_block( unchecked->get_block_id() ) );
    fixture1.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /// A split of the witnesses: @p short_side and @p long_side, at the same head, each get a branch of their own. The
  /// branch of @p short_side has @p short_length blocks, produced by five witnesses only, too few to make any of its
  /// blocks irreversible. The one of @p long_side has @p long_length blocks, produced by the other witnesses and, with
  /// @p vote_in_alice, by "alice", a witness @p long_side creates and votes in, which @p short_side doesn't have, so the
  /// witness schedules of the two sides drift apart. The branch changes the signing keys of @p key_changes of the
  /// witnesses producing it, all by default: with @p key_change_interval 0 in its first two blocks, so every block from
  /// the second on is signed with a key @p short_side's state doesn't give its producer, else one key every
  /// @p key_change_interval blocks. Returns the blocks of the branch of @p long_side.
  std::vector< std::shared_ptr<full_block_type> > build_split( hived_fixture& short_side, hived_fixture& long_side,
    uint32_t short_length, uint32_t long_length, uint32_t key_changes = std::numeric_limits< uint32_t >::max(),
    uint32_t key_change_interval = 0, bool vote_in_alice = true )
  {
    database& short_db = *short_side.db;
    database& long_db = *long_side.db;
    BOOST_REQUIRE( short_db.head_block_id() == long_db.head_block_id() );
    const fc::ecc::private_key init_key = short_side.init_account_priv_key;
    const fc::ecc::private_key new_key = database_fixture::generate_private_key( "split signing key" );
    const fc::ecc::private_key alice_key = database_fixture::generate_private_key( "alice" );
    // the blocks the fixture generated were signed with its committee key, which its producer took
    const auto key_of = [&]( const database& db, const account_name_type& witness ) -> const fc::ecc::private_key&
    {
      const public_key_type signing_key = db.get_witness( witness ).signing_key;
      for( const fc::ecc::private_key* key : { &init_key, &database_fixture::committee, &new_key, &alice_key } )
        if( signing_key == public_key_type( key->get_public_key() ) )
          return *key;
      BOOST_FAIL( "no key of witness " << std::string( witness ) );
      return init_key;
    };

    std::vector< std::string > witnesses;
    const auto& witness_idx = short_db.get_index< witness_index, by_name >();
    for( const witness_object& witness : witness_idx )
      witnesses.push_back( witness.owner );
    BOOST_REQUIRE_GE( witnesses.size(), 20u );
    const std::set< std::string > minority( witnesses.begin(), witnesses.begin() + 5 );

    witness::block_producer short_producer( short_side.get_chain_plugin() );
    for( uint32_t produced = 0; produced < short_length; ++produced )
    {
      uint32_t slot = 1;
      while( minority.count( short_db.get_scheduled_witness( slot ) ) == 0 )
        ++slot;
      const account_name_type witness = short_db.get_scheduled_witness( slot );
      GENERATE_BLOCK( short_producer, short_db.get_slot_time( slot ), witness, key_of( short_db, witness ), database::skip_nothing );
    }

    if( vote_in_alice )
    {
      long_side.account_create( "alice", alice_key.get_public_key() );
      long_side.vest( HIVE_INIT_MINER_NAME, "alice", HIVE_asset( 10'000 ), init_key );
      long_side.witness_create( "alice", alice_key, "url", alice_key.get_public_key(), HIVE_MIN_PRODUCER_REWARD );
      long_side.witness_vote( HIVE_INIT_MINER_NAME, "alice", init_key );
    }

    witness::block_producer long_producer( long_side.get_chain_plugin() );
    // of the witnesses producing it, not the minority
    std::set< std::string > keys_to_change( witnesses.end() - std::min< size_t >( key_changes, witnesses.size() - minority.size() ),
                                            witnesses.end() );
    std::vector< std::shared_ptr<full_block_type> > branch;
    while( branch.size() < long_length )
    {
      uint32_t slot = 1;
      while( minority.count( long_db.get_scheduled_witness( slot ) ) != 0 )
        ++slot;
      const account_name_type witness = long_db.get_scheduled_witness( slot );
      // a block is signed with the key its producer has before it, so the producer's own key changes in a later block
      const bool changes_keys = key_change_interval == 0 || branch.size() % key_change_interval == 0;
      for( auto itr = keys_to_change.begin(); changes_keys && itr != keys_to_change.end(); )
      {
        if( *itr == witness )
        {
          ++itr;
          continue;
        }
        witness_update_operation key_change;
        key_change.owner = *itr;
        key_change.url = "url";
        key_change.block_signing_key = new_key.get_public_key();
        key_change.fee = asset( 0, HIVE_SYMBOL );
        // each witness pays for its own
        long_side.push_transaction( key_change, init_key );
        itr = keys_to_change.erase( itr );
        if( key_change_interval != 0 )
          break;
      }
      branch.push_back( GENERATE_BLOCK( long_producer, long_db.get_slot_time( slot ), witness, key_of( long_db, witness ),
                                        database::skip_nothing ) );
    }
    BOOST_REQUIRE( keys_to_change.empty() || key_changes == std::numeric_limits< uint32_t >::max() );
    BOOST_REQUIRE_EQUAL( std::any_of( branch.begin(), branch.end(),
                                      []( const auto& block ) { return block->get_block_header().witness == "alice"; } ),
                         vote_in_alice );
    BOOST_REQUIRE( short_db.find_witness( "alice" ) == nullptr );
    return branch;
  }

  /// The serialized size of @p blocks in all
  uint64_t bytes_of_blocks( const std::vector< std::shared_ptr<full_block_type> >& blocks )
  {
    uint64_t bytes = 0;
    for( const auto& block : blocks )
      bytes += block->get_uncompressed_block_size();
    return bytes;
  }

  /// Whether the fork database of @p fixture has the block @p id among the blocks that link, or the block log has it
  bool is_linked_block( hived_fixture& fixture, const block_id_type& id )
  {
    const std::deque< block_id_type > ids{ id };
    return fixture.get_block_reader().find_first_item_not_in_blockchain( ids ) != ids.begin();
  }

  /// Pushes the blocks of @p blocks from @p first on to the chain of @p fixture as blocks of a sync that the connection
  /// @p sync_peer delivered, but those it has linked, which the p2p layer doesn't ask for
  /// (find_first_item_not_in_blockchain()); stops after the one that makes it switch forks. A block not stored
  /// (sync_block_refused_exception) is counted in @p refused, which must be given then. Returns the index of the block
  /// it stopped at, or the number of blocks
  size_t sync_blocks( hived_fixture& fixture, const std::vector< std::shared_ptr<full_block_type> >& blocks,
    size_t first = 0, uint32_t* refused = nullptr, uint64_t sync_peer = 1 )
  {
    for( size_t i = first; i < blocks.size(); ++i )
    {
      if( is_linked_block( fixture, blocks[ i ]->get_block_id() ) )
        continue;
      recording_block_flow_control< sync_block_flow_control > block_ctrl( blocks[ i ], database::skip_nothing, sync_peer );
      try
      {
        fixture.get_chain_plugin().push_block( block_ctrl );
      }
      catch( const sync_block_refused_exception& )
      {
        BOOST_REQUIRE( refused != nullptr );
        ++*refused;
        continue;
      }
      if( block_ctrl.forked() )
        return i;
    }
    return blocks.size();
  }
}

/// A node on the shorter side of a long split, its last irreversible block below the split, gets the longer branch as
/// sync blocks: more than MAX_UNCHECKED_BLOCKS of them, reaching more than MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD above
/// its head, signed with keys its state doesn't give their producers, and some by a witness it doesn't have. It stores
/// them unchecked, without relaying them or announcing a finished push (what the witness plugin fast-confirms), and
/// switches to the branch as soon as it is longer than its own; the blocks it stored are checked as they are applied
/// and handed over to be relayed, and the later ones apply on its head. Received live, the same blocks are held to the
/// bounds of unchecked blocks and the node stays on its branch, until the rest of the branch comes by sync.
BOOST_AUTO_TEST_CASE( longer_branch_of_unchecked_sync_blocks_switched_to )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t split_num = db1.head_block_num();

    const uint32_t short_length = fork_database::MAX_UNCHECKED_BLOCKS + 12;
    const uint32_t long_length = short_length + fork_database::MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD + 28;
    const auto longer = build_split( fixture1, fixture2, short_length, long_length );
    BOOST_REQUIRE_LE( db1.get_last_irreversible_block_num(), split_num );
    const uint32_t short_head_num = db1.head_block_num();
    BOOST_REQUIRE_GT( longer.back()->get_block_num(), short_head_num + fork_database::MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD );

    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    copy_chain( fixture1, chain_plugin3, db3, short_head_num );

    {
      released_blocks released( chain_plugin3 );
      finished_pushes finished( db3, chain_plugin3 );
      const block_id_type short_head = db3.head_block_id();
      const std::vector< std::shared_ptr<full_block_type> > up_to_head( longer.begin(), longer.begin() + short_length );
      BOOST_REQUIRE_EQUAL( sync_blocks( fixture3, up_to_head ), up_to_head.size() );
      BOOST_CHECK( db3.head_block_id() == short_head );
      // the first block of the branch is signed by a witness of the schedule, with its key: checked when stored, so
      // the only push announced as finished
      BOOST_CHECK_EQUAL( finished.count, 1u );
      BOOST_CHECK( released.ids.empty() );
      std::vector< block_id_type > applied_unchecked;
      for( size_t i = 0; i < up_to_head.size(); ++i )
      {
        BOOST_CHECK( is_linked_block( fixture3, up_to_head[ i ]->get_block_id() ) );
        BOOST_CHECK_EQUAL( chain_plugin3.is_unchecked_block( up_to_head[ i ]->get_block_id() ), i > 0 );
        if( i > 0 )
          applied_unchecked.push_back( up_to_head[ i ]->get_block_id() );
      }
      BOOST_CHECK_GT( applied_unchecked.size(), fork_database::MAX_UNCHECKED_BLOCKS );

      const size_t switched_at = sync_blocks( fixture3, longer, short_length );
      BOOST_REQUIRE_EQUAL( switched_at, short_length );
      BOOST_CHECK( db3.head_block_id() == longer[ switched_at ]->get_block_id() );
      // released once applied, in order; the oldest became irreversible as the switch applied them and left the fork
      // database before that (the pushed block is relayed by whoever pushed it)
      BOOST_REQUIRE( !released.ids.empty() );
      BOOST_REQUIRE_LE( released.ids.size(), applied_unchecked.size() );
      BOOST_CHECK( std::equal( released.ids.rbegin(), released.ids.rend(), applied_unchecked.rbegin() ) );
      for( const auto& block : up_to_head )
        BOOST_CHECK( !chain_plugin3.is_unchecked_block( block->get_block_id() ) );
      BOOST_CHECK( fixture3.get_block_reader().is_known_block( short_head ) );

      BOOST_CHECK_EQUAL( sync_blocks( fixture3, longer, switched_at + 1 ), longer.size() );
      BOOST_CHECK( db3.head_block_id() == longer.back()->get_block_id() );
      BOOST_CHECK_EQUAL( finished.count, 1 + longer.size() - switched_at );
      fixture3.validate_database();
    }

    {
      // a copy like the one above: fixture1 has state of its own set outside its blocks, which a switch pops
      fc::temp_directory dir4( hive::utilities::temp_directory_path() );
      SET_UP_FIXTURE_SUFFIX( dir4.path().string(), 4, common_logging_config );
      copy_chain( fixture1, chain_plugin4, db4, short_head_num );
      const block_id_type short_head = db4.head_block_id();
      for( size_t i = 0; i < longer.size(); ++i )
      {
        p2p_block_flow_control block_ctrl( longer[ i ], database::skip_nothing );
        try
        {
          BOOST_CHECK( !chain_plugin4.push_block( block_ctrl ) );
        }
        catch( const unlinkable_block_exception& )
        {
          // stored among the blocks that don't link: its parent was dropped
          BOOST_CHECK_GT( i, fork_database::MAX_UNCHECKED_BLOCKS + 1 );
        }
      }
      BOOST_CHECK( db4.head_block_id() == short_head );
      for( size_t i = 0; i < longer.size(); ++i )
        BOOST_CHECK_EQUAL( is_linked_block( fixture4, longer[ i ]->get_block_id() ), i <= fork_database::MAX_UNCHECKED_BLOCKS );

      BOOST_CHECK_EQUAL( sync_blocks( fixture4, longer ), short_length );
      BOOST_CHECK_EQUAL( sync_blocks( fixture4, longer, short_length + 1 ), longer.size() );
      BOOST_CHECK( db4.head_block_id() == longer.back()->get_block_id() );
      fixture4.validate_database();
    }
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /// A fixture with sync-unchecked-blocks-budget at @p budget, in @p dir, with the logging of @p logging_config
  std::unique_ptr< hived_fixture > fixture_with_sync_budget( const fc::temp_directory& dir, const std::string& budget,
    const fc::optional< fc::logging_config >& logging_config )
  {
    auto fixture = std::make_unique< hived_fixture >( true /*remove_db_files*/, true /*disable_p2p*/, dir.path().string() );
    fixture->set_logging_config( logging_config );
    fixture->postponed_init( {
      hived_fixture::config_line_t( { "shared-file-dir", { dir.path().string() } } ),
      hived_fixture::config_line_t( { "sync-unchecked-blocks-budget", { budget } } ) } );
    return fixture;
  }
}

/// With the smallest budget of unchecked sync blocks (sync-unchecked-blocks-budget, the largest block size), holding
/// the longer branch of a split up to above the node's head, the node switches to the branch once it is longer than its
/// own and applies the rest of it on its head. A branch whose blocks up to the node's head take more than the budget is
/// stored up to the budget and no more: the sync block past it is not stored and reported as such
/// (sync_block_refused_exception, so the p2p layer pauses the sync), the blocks above it are not stored for want of a
/// parent, however often they come, and the node stays on its branch. The blocks stored never take more than the
/// budget.
BOOST_AUTO_TEST_CASE( unchecked_sync_blocks_held_to_budget )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const block_id_type split_id = db1.head_block_id();

    const uint32_t short_length = 40;
    const auto longer = build_split( fixture1, fixture2, short_length, 3 * short_length );
    const uint64_t budget = HIVE_MAX_BLOCK_SIZE;
    BOOST_REQUIRE_LT( bytes_of_blocks( longer ), budget );
    // a branch of large blocks, signed with a key no witness has (never applied, as the node never switches to it)
    const fc::ecc::private_key foreign_key = database_fixture::generate_private_key( "foreign" );
    std::vector< std::shared_ptr<full_block_type> > large;
    for( block_id_type previous = split_id; large.size() < longer.size(); previous = large.back()->get_block_id() )
      large.push_back( padded_block_on( previous, longer[ large.size() ]->get_block_header().witness,
                                        longer[ large.size() ]->get_block_header().timestamp, foreign_key, 120000 ) );
    size_t held_up_to = 0;
    for( uint64_t bytes = 0; held_up_to < large.size() && bytes + large[ held_up_to ]->get_uncompressed_block_size() <= budget; )
      bytes += large[ held_up_to++ ]->get_uncompressed_block_size();
    BOOST_REQUIRE_LT( held_up_to, short_length );

    for( const bool fits : { true, false } )
      BOOST_TEST_CONTEXT( ( fits ? "the branch fits the budget" : "the branch takes more than the budget" ) )
      {
        const auto& branch = fits ? longer : large;
        fc::temp_directory dir3( hive::utilities::temp_directory_path() );
        const auto fixture3 = fixture_with_sync_budget( dir3, std::to_string( budget ), common_logging_config );
        database& db3 = *fixture3->db;
        hive::plugins::chain::chain_plugin& chain_plugin3 = fixture3->get_chain_plugin();
        copy_chain( fixture1, chain_plugin3, db3, db1.head_block_num() );
        const block_id_type short_head = db3.head_block_id();

        const auto held_bytes = [&]()
        {
          uint64_t bytes = 0;
          for( const auto& block : branch )
            if( chain_plugin3.is_unchecked_block( block->get_block_id() ) && is_linked_block( *fixture3, block->get_block_id() ) )
              bytes += block->get_uncompressed_block_size();
          return bytes;
        };
        uint32_t refused = 0;
        size_t switched_at = branch.size();
        for( size_t i = 0; i < branch.size() && switched_at == branch.size(); ++i )
        {
          if( sync_blocks( *fixture3, { branch[ i ] }, 0, &refused ) == 0 )
            switched_at = i;
          BOOST_REQUIRE_LE( held_bytes(), budget );
        }

        if( fits )
        {
          BOOST_CHECK_EQUAL( switched_at, short_length );
          BOOST_CHECK_EQUAL( refused, 0u );
          BOOST_CHECK_EQUAL( sync_blocks( *fixture3, branch, switched_at + 1 ), branch.size() );
          BOOST_CHECK( db3.head_block_id() == branch.back()->get_block_id() );
          BOOST_CHECK_EQUAL( held_bytes(), 0u );
        }
        else
        {
          BOOST_CHECK_EQUAL( switched_at, branch.size() );
          // the block past the budget, and every block above it for want of a parent
          BOOST_CHECK_EQUAL( refused, branch.size() - held_up_to );
          BOOST_CHECK_EQUAL( held_bytes(), bytes_of_blocks( { branch.begin(), branch.begin() + held_up_to } ) );
          for( size_t i = 0; i < branch.size(); ++i )
            BOOST_CHECK_EQUAL( fixture3->get_block_reader().is_known_block( branch[ i ]->get_block_id() ), i < held_up_to );
          refused = 0;
          BOOST_CHECK_EQUAL( sync_blocks( *fixture3, branch, 0, &refused ), branch.size() );
          BOOST_CHECK_EQUAL( refused, branch.size() - held_up_to );
          BOOST_CHECK( db3.head_block_id() == short_head );
        }
        fixture3->validate_database();
      }
  }
  FC_LOG_AND_RETHROW()
}

/// A budget of unchecked sync blocks smaller than the largest block is refused at start, with an error naming the
/// option
BOOST_AUTO_TEST_CASE( sync_unchecked_blocks_budget_below_largest_block_refused )
{
  try
  {
    fc::temp_directory dir( hive::utilities::temp_directory_path() );
    BOOST_CHECK_EXCEPTION( fixture_with_sync_budget( dir, std::to_string( HIVE_MAX_BLOCK_SIZE - 1 ), fc::logging_config() ),
                           fc::exception, []( const fc::exception& e )
    {
      return e.to_detail_string().find( "sync-unchecked-blocks-budget" ) != std::string::npos;
    } );
  }
  FC_LOG_AND_RETHROW()
}

namespace
{
  /// Sets up the three nodes of a split: @p fixture1, generated past the split, takes the shorter side, a copy of it the
  /// longer one, whose branch build_split() builds with @p key_changes and @p key_change_interval and @p vote_in_alice,
  /// and @p fixture3, a copy of @p fixture1 up to its head, the node on the shorter side the tests sync. Returns the
  /// longer branch; @p split_id is set to the block both sides share last
  std::vector< std::shared_ptr<full_block_type> > set_up_split( hived_fixture& fixture1, hived_fixture& fixture3,
    const fc::optional< fc::logging_config >& logging_config, uint32_t short_length, uint32_t long_length,
    block_id_type& split_id, uint32_t key_changes = std::numeric_limits< uint32_t >::max(), uint32_t key_change_interval = 0,
    bool vote_in_alice = true )
  {
    database& db1 = *fixture1.db;
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const uint32_t split_num = db1.head_block_num();
    split_id = db1.head_block_id();
    const auto longer = build_split( fixture1, fixture2, short_length, long_length, key_changes, key_change_interval,
                                     vote_in_alice );
    BOOST_REQUIRE_LE( db1.get_last_irreversible_block_num(), split_num );
    copy_chain( fixture1, fixture3.get_chain_plugin(), *fixture3.db, db1.head_block_num() );
    return longer;
  }

  /// The node of @p fixture, on the shorter side of a split at @p split_id whose longer branch is @p longer, gets from one
  /// connection, as sync blocks, MAX_UNCHECKED_BLOCKS_PER_HEIGHT branches that fork at the split and don't reach above
  /// its head, signed with a key no witness has, and the first block of one more at their heights, which it refuses;
  /// then the longer branch from another connection, with the first one still holding its branches. Requires the node
  /// to switch to the longer branch as soon as it is longer than its own, and to apply the rest of it.
  void require_split_healed_beside_foreign_branches( hived_fixture& fixture, const block_id_type& split_id,
    const std::vector< std::shared_ptr<full_block_type> >& longer )
  {
    database& db = *fixture.db;
    const block_id_type short_head = db.head_block_id();
    const uint32_t short_length = db.head_block_num() - block_header::num_from_id( split_id );
    const uint64_t foreign_peer = 2;
    const uint64_t honest_peer = 3;
    const fc::ecc::private_key foreign_key = database_fixture::generate_private_key( "foreign" );
    for( uint32_t b = 0; b <= fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT; ++b )
    {
      const bool one_more = b == fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT;
      std::vector< std::shared_ptr<full_block_type> > branch;
      for( block_id_type previous = split_id; branch.size() < ( one_more ? 1 : short_length ); previous = branch.back()->get_block_id() )
        branch.push_back( signed_block_on( previous, longer[ branch.size() ]->get_block_header().witness,
                                           longer[ branch.size() ]->get_block_header().timestamp + b, foreign_key ) );
      uint32_t refused = 0;
      BOOST_REQUIRE_EQUAL( sync_blocks( fixture, branch, 0, &refused, foreign_peer ), branch.size() );
      BOOST_REQUIRE_EQUAL( refused, one_more ? 1u : 0u );
      BOOST_REQUIRE_EQUAL( fixture.get_block_reader().is_known_block( branch.back()->get_block_id() ), !one_more );
    }
    BOOST_REQUIRE( db.head_block_id() == short_head );

    BOOST_CHECK_EQUAL( sync_blocks( fixture, longer, 0, nullptr, honest_peer ), short_length );
    BOOST_CHECK( db.head_block_id() == longer[ short_length ]->get_block_id() );
    BOOST_CHECK_EQUAL( sync_blocks( fixture, longer, short_length + 1, nullptr, honest_peer ), longer.size() );
    BOOST_CHECK( db.head_block_id() == longer.back()->get_block_id() );
    fixture.validate_database();
  }
}

/// A node on the shorter side of a split gets, as sync blocks from one connection, four branches that fork at its last
/// irreversible block and don't reach above its head, signed with a key no witness has; then the longer branch from
/// another connection. The first connection's branches don't count against the second one's bounds, so the node
/// stores the longer branch beside them and switches to it as soon as it is longer than its own.
BOOST_AUTO_TEST_CASE( sync_branches_of_another_connection_leave_room_for_a_longer_one )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    block_id_type split_id;
    const auto longer = set_up_split( fixture1, fixture3, common_logging_config, 40, 120, split_id );
    require_split_healed_beside_foreign_branches( fixture3, split_id, longer );
  }
  FC_LOG_AND_RETHROW()
}

/// As above, for a split of 400 blocks on the longer side (300 on the node's) whose branch changes the signing key of
/// one of its producers every 40 blocks, 10 in all, without a new witness: the node heals from the one connection with
/// the longer branch, the other one holding its branches.
BOOST_AUTO_TEST_CASE( split_with_key_changes_healed_beside_foreign_branches )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    block_id_type split_id;
    const auto longer = set_up_split( fixture1, fixture3, common_logging_config, 300, 400, split_id, 10, 40, false );
    BOOST_REQUIRE_EQUAL( longer.size(), 400u );
    require_split_healed_beside_foreign_branches( fixture3, split_id, longer );
  }
  FC_LOG_AND_RETHROW()
}

/// As above, for a split whose longer side votes in a witness the shorter side doesn't have and leaves the signing keys
/// alone: the schedules of the two sides drift apart, so the blocks of the longer branch by witnesses outside the
/// node's schedules are kept unchecked until the switch.
BOOST_AUTO_TEST_CASE( split_with_schedule_drift_healed_beside_foreign_branches )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    block_id_type split_id;
    const auto longer = set_up_split( fixture1, fixture3, common_logging_config, 100, 150, split_id, 0 );
    require_split_healed_beside_foreign_branches( fixture3, split_id, longer );
  }
  FC_LOG_AND_RETHROW()
}

/// A branch of sync blocks whose lower block, kept unchecked, fails only on this node when the node switches to the
/// branch on the sync block that makes it longer than its own: a plugin fails as the block is applied, for another
/// reason than resource credits. That sync block is refused without an exception, so the p2p layer doesn't blame the
/// peer that listed the branch; the node stays on its branch, and the failed block is not remembered as one that can
/// never be applied, so the node switches to the branch once it is synced again with the plugin working.
BOOST_AUTO_TEST_CASE( sync_branch_failing_on_this_node_refuses_the_sync_block )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    block_id_type split_id;
    const uint32_t short_length = 40;
    const auto longer = set_up_split( fixture1, fixture3, common_logging_config, short_length, 3 * short_length, split_id );
    const block_id_type short_head = db3.head_block_id();

    const std::vector< std::shared_ptr<full_block_type> > up_to_head( longer.begin(), longer.begin() + short_length );
    BOOST_REQUIRE_EQUAL( sync_blocks( fixture3, up_to_head ), up_to_head.size() );
    const auto& failing = longer[ 5 ];
    BOOST_REQUIRE( chain_plugin3.is_unchecked_block( failing->get_block_id() ) );
    {
      failing_plugin failing_on( db3, chain_plugin3, failing->get_block_id() );
      recording_block_flow_control< sync_block_flow_control > block_ctrl( longer[ short_length ], database::skip_nothing, 1 );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin3.push_block( block_ctrl ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.refused() );
    }
    BOOST_CHECK( db3.head_block_id() == short_head );
    BOOST_CHECK( !fixture3.get_block_reader().is_known_block( failing->get_block_id() ) );
    BOOST_CHECK( !fixture3.get_block_reader().is_known_block( longer[ short_length ]->get_block_id() ) );

    BOOST_CHECK_EQUAL( sync_blocks( fixture3, longer ), short_length );
    BOOST_CHECK( db3.head_block_id() == longer[ short_length ]->get_block_id() );
    fixture3.validate_database();
  }
  FC_LOG_AND_RETHROW()
}

/// A branch of sync blocks whose first block above the split, kept unchecked, fails when the node switches to the
/// branch on the sync block that makes it longer than the node's own: that sync block fails, the branch is removed
/// whole, the node stays on its branch and the room the branch took is free (the longer branch is stored and switched
/// to). The same branch received live is refused without an exception.
BOOST_AUTO_TEST_CASE( sync_branch_failing_at_lower_unchecked_block_fails_the_sync_block )
{
  try
  {
    SET_UP_CLEAN_DATABASE_FIXTURE_SUFFIX( 1 )
    auto common_logging_config = fixture1.get_logging_config();
    fixture1.generate_blocks( 63 );
    fc::temp_directory dir2( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir2.path().string(), 2, common_logging_config );
    copy_chain( fixture1, chain_plugin2, db2, db1.head_block_num() );
    const block_id_type split_id = db1.head_block_id();

    const uint32_t short_length = 40;
    const auto longer = build_split( fixture1, fixture2, short_length, 3 * short_length );
    const uint32_t short_head_num = db1.head_block_num();

    fc::temp_directory dir3( hive::utilities::temp_directory_path() );
    SET_UP_FIXTURE_SUFFIX( dir3.path().string(), 3, common_logging_config );
    copy_chain( fixture1, chain_plugin3, db3, short_head_num );
    const block_id_type short_head = db3.head_block_id();

    // a branch one block longer than the node's, signed with a key its producers don't have: kept unchecked, it fails
    // at its first block when applied
    const auto failing_branch = [&]( const std::string& seed )
    {
      const fc::ecc::private_key key = database_fixture::generate_private_key( seed );
      std::vector< std::shared_ptr<full_block_type> > branch;
      for( block_id_type previous = split_id; branch.size() <= short_length; previous = branch.back()->get_block_id() )
        branch.push_back( signed_block_on( previous, longer[ branch.size() ]->get_block_header().witness,
                                           longer[ branch.size() ]->get_block_header().timestamp, key ) );
      BOOST_REQUIRE_EQUAL( branch.back()->get_block_num(), short_head_num + 1 );
      return branch;
    };

    const auto synced = failing_branch( "synced" );
    const std::vector< std::shared_ptr<full_block_type> > below_tip( synced.begin(), synced.end() - 1 );
    BOOST_REQUIRE_EQUAL( sync_blocks( fixture3, below_tip ), below_tip.size() );
    for( const auto& block : below_tip )
      BOOST_REQUIRE( chain_plugin3.is_unchecked_block( block->get_block_id() ) );
    {
      recording_block_flow_control< sync_block_flow_control > block_ctrl( synced.back(), database::skip_nothing, 1 );
      BOOST_CHECK_THROW( chain_plugin3.push_block( block_ctrl ), fc::exception );
      BOOST_CHECK( !block_ctrl.refused() );
    }
    BOOST_CHECK( db3.head_block_id() == short_head );
    for( const auto& block : synced )
      BOOST_CHECK( !fixture3.get_block_reader().is_known_block( block->get_block_id() ) );

    const auto relayed = failing_branch( "relayed" );
    for( size_t i = 0; i + 1 < relayed.size(); ++i )
    {
      recording_p2p_block_flow_control block_ctrl( relayed[ i ], database::skip_nothing );
      BOOST_REQUIRE( !chain_plugin3.push_block( block_ctrl ) );
      BOOST_REQUIRE( block_ctrl.kept_unchecked() );
    }
    {
      recording_p2p_block_flow_control block_ctrl( relayed.back(), database::skip_nothing );
      bool switched = true;
      BOOST_CHECK_NO_THROW( switched = chain_plugin3.push_block( block_ctrl ) );
      BOOST_CHECK( !switched );
      BOOST_CHECK( block_ctrl.refused() );
    }
    BOOST_CHECK( db3.head_block_id() == short_head );
    BOOST_CHECK( !fixture3.get_block_reader().is_known_block( relayed.front()->get_block_id() ) );

    BOOST_CHECK_EQUAL( sync_blocks( fixture3, longer ), short_length );
    BOOST_CHECK( db3.head_block_id() == longer[ short_length ]->get_block_id() );
    fixture3.validate_database();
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
        std::vector< std::shared_ptr< full_block_type > > blocks = branch;
        blocks.push_back( checked_head );
        blocks.push_back( unchecked_head );
        for( const auto& block : blocks )
        {
          // a state head above every block keeps them all in the fork database without applying any
          existing_block_flow_control block_ctrl( block );
          writer.push_block( block, block_ctrl, std::numeric_limits< uint32_t >::max(), block_id_type(),
                             database::skip_merkle_check, nullptr, nullptr );
          BOOST_REQUIRE( block_ctrl.ignored() );
        }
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
      bfc.expect( bfc.END_PROCESSING );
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
      bfc.expect( bfc.END_PROCESSING );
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
