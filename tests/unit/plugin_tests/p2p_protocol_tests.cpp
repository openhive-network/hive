#ifdef IS_TEST_NET
#include <boost/test/unit_test.hpp>

#include "../db_fixture/witness_fixture.hpp"
#include "../db_fixture/p2p_test_peer.hpp"

#include <hive/chain/block_compression_dictionaries.hpp>
#include <hive/chain/block_flow_control.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/transaction_flow_control.hpp>
#include <hive/chain/notifications.hpp>
#include <hive/plugins/p2p/p2p_plugin.hpp>
#include <hive/utilities/tempdir.hpp>

#include <graphene/net/config.hpp>
#include <graphene/net/core_messages.hpp>
#include <graphene/net/node_configuration.hpp>

#include <fc/bitutil.hpp>
#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <fc/log/appender.hpp>
#include <fc/log/log_message.hpp>
#include <fc/log/logger_config.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

/**
 * One node under test, test peers talking to it message by message (#1093). Each case starts its own node,
 * so cases can't affect each other through node-wide state; within a case, independent scenarios share the
 * node, each on connections of its own.
 *
 * Most cases don't need the node to produce blocks, so they start an idle node: no witness and genesis in
 * the past, which saves waiting for genesis and block slots (start and shutdown take a few hundred ms). Blocks it
 * should have are generated at once with debug_node; blocks it should sync from a test peer are generated
 * by a short-lived source node with the same genesis (generate_chain()). An idle node is not at live sync,
 * so it ignores transaction advertisements: the cases that need it to fetch or relay transactions start a
 * producing node (the witness_fixture default, genesis 3 s ahead and a block every 3 s); those that need its pending
 * pool to hold still while they check it stop its block production (stop_block_production()). Blocks an idle node
 * should get in live mode come from a peer that delivers them when asked but doesn't offer them for sync
 * (test_peer::provide_blocks()). A pruned node is an idle node without a block log (block-log-split 0), which
 * keeps only its last irreversible block. A case that needs a hived peer, not a scripted one, to follow what the node
 * does starts a second_node connected to the node only.
 *
 * Assertions use what the test peer received (replies, rejection codes, closing reasons) and when its
 * connection closed, then the node's view (connected peers) and its chain, never the logs.
 *
 * Cases marked (T) in their comment wait for one of the node's timeouts. They set the timeouts they can to
 * 1-2 s, assert "not before the timeout" and "by the timeout plus generous slack", and run sequentially.
 */

namespace {

using namespace p2p_tests;
using namespace graphene::net;
using hive::plugins::p2p::p2p_plugin;

using block_ptr = std::shared_ptr< hive::chain::full_block_type >;

/// generous deadline for anything the node does in response to a message
const fc::microseconds reply_timeout = fc::seconds( 15 );
/// how long a "nothing else happens" check waits
const fc::microseconds quiet_period = fc::seconds( 2 );

/// A copy of @p block on @p previous, signed with @p key
block_ptr block_on( const block_ptr& block, const block_id_type& previous, const fc::ecc::private_key& key )
{
  hive::chain::signed_block copy = block->get_block();
  copy.previous = previous;
  return hive::chain::full_block_type::create_from_block_header_and_transactions( copy, block->get_full_transactions(), &key );
}

/// A copy of @p block on @p previous naming @p witness as its producer, signed with @p key
block_ptr block_by_on( const block_ptr& block, const block_id_type& previous, const std::string& witness,
                       const fc::ecc::private_key& key )
{
  hive::chain::signed_block copy = block->get_block();
  copy.previous = previous;
  copy.witness = witness;
  return hive::chain::full_block_type::create_from_block_header_and_transactions( copy, block->get_full_transactions(), &key );
}

struct p2p_protocol_fixture : public witness_fixture
{
  p2p_protocol_fixture() : peer_thread( "test_peers" ) {}

  /**
   * Generates @p count empty blocks on a separate node with the genesis the next start_node() will use,
   * so the node under test can sync them from a test peer. With @p fork_at, the slot before block
   * fork_at is missed, so that block and every later one differ from those of a chain without the gap.
   */
  std::vector< block_ptr > generate_chain( uint32_t count, uint32_t fork_at = 0 )
  {
    return generate_on_source( count, [&]( witness_fixture& source )
    {
      if( fork_at == 0 )
        source.schedule_blocks( count );
      else
      {
        source.schedule_blocks( fork_at - 1 );
        source.db_plugin->debug_generate_blocks( source.init_account_priv_key, 1, source.default_skip, 1, false );
        source.schedule_blocks( count - fork_at );
      }
    } );
  }

  /**
   * As generate_chain(), but the init miner changes its signing key to @p new_key in block @p change_at, which it
   * signs with its old key, and signs every later block with the new one. So that block and every later one differ
   * from those of a chain without the change.
   */
  std::vector< block_ptr > generate_chain_changing_key( uint32_t count, uint32_t change_at, const fc::ecc::private_key& new_key )
  {
    std::vector< block_ptr > blocks = generate_on_source( count, [&]( witness_fixture& source )
    {
      source.schedule_blocks( change_at - 1 );
      witness_update_operation key_change;
      key_change.owner = HIVE_INIT_MINER_NAME;
      key_change.url = "url";
      key_change.block_signing_key = new_key.get_public_key();
      key_change.fee = asset( 0, HIVE_SYMBOL );
      source.schedule_transaction( key_change );
      // the block producer checks the key against the state with the change pending, so the block that makes the
      // change is produced unsigned, and signed below
      fc::time_point_sec slot_time;
      source.db->with_read_lock( [&]() { slot_time = source.db->get_slot_time( 1 ); } );
      source.get_chain_plugin().push_generate_block_request( std::make_shared< generate_block_flow_control >(
        slot_time, HIVE_INIT_MINER_NAME, source.init_account_priv_key, source.default_skip | database::skip_witness_signature ) );
      source.db_plugin->debug_generate_blocks( new_key, count - change_at, source.default_skip, 0, false );
    } );
    BOOST_REQUIRE_EQUAL( blocks[ change_at - 1 ]->get_full_transactions().size(), 1u );
    // signed, that block has another id, which the later blocks are moved onto
    blocks[ change_at - 1 ] = block_on( blocks[ change_at - 1 ], blocks[ change_at - 1 ]->get_block_header().previous,
                                        init_account_priv_key );
    for( uint32_t i = change_at; i < count; ++i )
      blocks[ i ] = block_on( blocks[ i ], blocks[ i - 1 ]->get_block_id(), new_key );
    return blocks;
  }

  /**
   * Starts the node under test, listening on loopback. @p extra_p2p_parameters (JSON members, comma
   * separated) are added to the p2p-parameters, @p extra_config to the other options. Unless
   * @p produce_blocks, the node has no witness and its genesis is in the past.
   */
  void start_node( const std::string& extra_p2p_parameters = "", bool produce_blocks = false,
                   const config_arg_override_t& extra_config = {} )
  {
    if( _source_logging_config )
      set_logging_config( _source_logging_config );
    std::string p2p_parameters = R"({"listen_endpoint":"127.0.0.1:0","accept_incoming_connections":true)";
    if( !extra_p2p_parameters.empty() )
      p2p_parameters += "," + extra_p2p_parameters;
    p2p_parameters += "}";
    config_arg_override_t config = extra_config;
    config.emplace_back( config_line_t( { "p2p-parameters", { p2p_parameters } } ) );
    if( produce_blocks )
      initialize( 3, {}, { "initminer" }, config );
    else
    {
      choose_past_genesis();
      initialize( 0, {}, {}, config );
    }
    fc::logger::get( "user" ).set_log_level( fc::log_level::info );
  }

  /// Runs @p body on its own thread against the started node, then shuts the node down
  void run( const std::function< void() >& body )
  {
    BOOST_SCOPE_EXIT( this_ )
    {
      test::shut_down( this_->theApp );
    } BOOST_SCOPE_EXIT_END

    bool test_passed = false;
    fc::thread api_thread;
    auto done = api_thread.async( [&]()
    {
      BOOST_SCOPE_EXIT( this_ ) { this_->theApp.generate_interrupt_request(); } BOOST_SCOPE_EXIT_END
      try
      {
        body();
        test_passed = !theApp.is_interrupt_request();
      }
      CATCH( "API" )
    } );
    done.wait();
    theApp.wait4interrupt_request();
    test::shut_down( theApp );
    db = nullptr; // prevent fixture destructor from accessing database after it was closed
    BOOST_REQUIRE( test_passed );
  }

  p2p_plugin& p2p() { return theApp.get_plugin< p2p_plugin >(); }

  fc::ip::endpoint node_endpoint() { return p2p().get_info()[ "listening_on" ].as< fc::ip::endpoint >(); }

  std::unique_ptr< test_peer > make_peer( const std::string& name )
  {
    return std::make_unique< test_peer >( peer_thread, db->get_chain_id(), name );
  }

  /// Connects @p peer and waits until the handshake is done and the node asked it for block ids, i.e. it is active
  void connect_active( test_peer& peer )
  {
    peer.connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( peer.wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
  }

  /// Connects @p peer and waits until the node considers it in sync, so it advertises items to it
  void connect_in_sync( test_peer& peer )
  {
    connect_active( peer );
    BOOST_REQUIRE( wait_until( [&]() { return peer.in_sync(); }, reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]()
    {
      if( peer.node_considers_us_in_sync() )
        return true;
      peer.tell_head( head_block_id() );
      fc::usleep( fc::milliseconds( 200 ) );
      return peer.node_considers_us_in_sync();
    }, reply_timeout ) );
  }

  /// whether the node lists @p peer among its connections
  bool node_lists( const test_peer& peer )
  {
    const fc::ip::endpoint endpoint = peer.endpoint();
    const std::vector< hive::plugins::p2p::api_peer_status > peers = p2p().get_connected_peers();
    return std::any_of( peers.begin(), peers.end(), [&]( const hive::plugins::p2p::api_peer_status& p ) { return p.host == endpoint; } );
  }

  size_t number_of_connections() { return p2p().get_connected_peers().size(); }

  /// How many of the node's connections are @p state: "handshaking", "closing" or "terminating" (see get_info())
  uint32_t connections_in( const std::string& state ) { return p2p().get_info()[ state + "_connection_count" ].as< uint32_t >(); }

  /// How many connections the node holds that are not active: handshaking, closing or terminating
  uint32_t inactive_connections() { return connections_in( "handshaking" ) + connections_in( "closing" ) + connections_in( "terminating" ); }

  /// What the node reports of its connection to @p peer; requires that it lists it
  fc::variant_object peer_info( const test_peer& peer ) { return peer_info( peer.endpoint() ); }

  /// What the node reports of its connection from @p endpoint; requires that it lists it
  fc::variant_object peer_info( const fc::ip::endpoint& endpoint )
  {
    for( const hive::plugins::p2p::api_peer_status& status : p2p().get_connected_peers() )
      if( status.host == endpoint )
        return status.info;
    BOOST_FAIL( "the node does not list the peer" );
    return fc::variant_object();
  }

  /// Syncs the node under test to block @p count of @p chain from a short-lived source peer
  void sync_node( const std::vector< block_ptr >& chain, uint32_t count )
  {
    auto source = make_peer( "initial source" );
    source->serve_blocks( std::vector< block_ptr >( chain.begin(), chain.begin() + count ) );
    source->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_block_num() == count; }, fc::seconds( 30 ) ), "head is " << get_block_num() );
    BOOST_REQUIRE( wait_until( [&]() { return source->in_sync(); }, reply_timeout ) );
  }

  /// Connects a peer that delivers the blocks of @p chain it is asked for but offers none for sync (see provide_blocks())
  std::unique_ptr< test_peer > connect_live_peer( const std::string& name, const std::vector< block_ptr >& chain )
  {
    auto peer = make_peer( name );
    peer->provide_blocks( chain );
    connect_active( *peer );
    return peer;
  }

  /**
   * Connects through @p link a peer that delivers the blocks of @p chain it is asked for, and has it deliver block
   * @p delivered_num, so the node asks it for blocks before peers that never delivered one
   */
  std::unique_ptr< test_peer > connect_proven_peer_through( throttling_relay& link, const std::string& name,
                                                            const std::vector< block_ptr >& chain, uint32_t delivered_num )
  {
    auto peer = make_peer( name );
    peer->provide_blocks( chain );
    peer->connect( link.listen() );
    BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    peer->advertise( block_message_type, { item_hash_t( chain[ delivered_num - 1 ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( delivered_num ), "head is " << get_block_num() );
    return peer;
  }

  /**
   * Throttles @p link so that a message carrying @p block reaches the node one AES block at a time, spread over @p time.
   * The read the relay already waits on is not throttled: the next message the peer sends (an advertisement) passes
   * at once, and the ones after it, the block, are throttled
   */
  static void stream_through( throttling_relay& link, const block_ptr& block, fc::microseconds time )
  {
    const message delivery{ block_message( block ) };
    const size_t aes_blocks = ( sizeof( message_header ) + delivery.size + 15 ) / 16;
    link.throttle( 16, fc::microseconds( time.count() / int64_t( aes_blocks ) ) );
  }

  /**
   * Stops a producing node's block production for the rest of the case, so that what the case puts in the pending
   * pool stays there however long its checks take. The node stays at live sync for a minute after its last block.
   * A block the witness plugin began producing before the stop can still land after this returns (it waits a block
   * interval for one), but no later one does.
   */
  void stop_block_production()
  {
    // under the write lock: the witness plugin reads its witnesses while it applies a block
    db->with_write_lock( [&]() { witness_plugin->set_witnesses( {} ); } );
    fc::usleep( fc::seconds( HIVE_BLOCK_INTERVAL ) );
  }

  /// Waits until the pending pool size the node's fetch gate reads exceeds @p threshold or a block comes; requires one of them
  void wait_for_pool_over( uint64_t threshold, uint32_t head )
  {
    BOOST_REQUIRE_MESSAGE( wait_until( [&]()
    {
      return get_chain_plugin().get_published_pending_transactions_size() > threshold || get_block_num() != head;
    }, reply_timeout ), "the pending pool is " << get_chain_plugin().get_published_pending_transactions_size() << " bytes" );
  }

  bool head_reaches( uint32_t num, fc::microseconds timeout = reply_timeout )
  {
    return wait_until( [&]() { return get_block_num() >= num; }, timeout );
  }

  uint32_t last_irreversible_block_num()
  {
    uint32_t num = 0;
    db->with_read_lock( [&]() { num = db->get_last_irreversible_block_num(); } );
    return num;
  }

  block_id_type head_block_id()
  {
    block_id_type head;
    db->with_read_lock( [&]() { head = db->head_block_id(); } );
    return head;
  }

  block_id_type block_id( uint32_t num ) { return get_block_reader().get_block_by_number( num )->get_block_id(); }

  /// Sends @p request and returns the node's next reply of type T::type
  template< typename T >
  T request( test_peer& peer, const message& request )
  {
    const size_t before = peer.count( T::type );
    peer.send( request );
    BOOST_REQUIRE_MESSAGE( peer.wait_for( T::type, reply_timeout, before + 1 ), "no reply of type " << T::type );
    return peer.received_as< T >()[ before ];
  }

  /**
   * Has the node measure @p source's delivery time of @p block, which @p source advertises and is asked for: @p rival
   * advertises the block once the request came, and @p source sends its copy @p delay after the request, but not before
   * the node answered a current_time_request @p rival sent after its advertisement. The node handles a connection's
   * messages in order, so by then it has the advertisement: the copy is one another peer could give. The request and
   * the reply are polled for each millisecond, as the polling adds to the time measured
   */
  void measure_block_delivery( test_peer& source, fc::microseconds delay, test_peer& rival, const block_ptr& block )
  {
    const item_hash_t id( block->get_block_id() );
    const fc::microseconds interval = fc::milliseconds( 1 );
    source.ignore( fetch_items_message_type );
    source.advertise( block_message_type, { id } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( source, id ) != 0; }, reply_timeout, interval ) );
    rival.advertise( block_message_type, { id } );
    const size_t replies = rival.count( current_time_reply_message_type );
    rival.send( current_time_request_message( fc::time_point::now() ) );
    BOOST_REQUIRE( wait_until( [&]() { return rival.count( current_time_reply_message_type ) > replies; }, reply_timeout, interval ) );
    fc::sleep_until( first_request_time( source, id ) + delay );
    source.send( block_message( block ) );
  }

  /// Requires the node to close @p peer's connection with a closing_connection_message whose reason contains @p reason
  static void require_closed_with( const test_peer& peer, const std::string& reason )
  {
    BOOST_REQUIRE_MESSAGE( peer.wait_closed( reply_timeout ), "the node did not close the connection" );
    const fc::optional< closing_connection_message > closing = peer.closing_message();
    BOOST_REQUIRE_MESSAGE( closing, "the node closed the connection without a closing_connection_message" );
    BOOST_CHECK_MESSAGE( closing->reason_for_closing.find( reason ) != std::string::npos,
                         "closing reason '" << closing->reason_for_closing << "' does not contain '" << reason << "'" );
  }

  /// Requires the node to reject @p peer's hello with @p code and then close the connection
  static void require_rejected( const test_peer& peer, rejection_reason_code code )
  {
    BOOST_REQUIRE_MESSAGE( peer.wait_closed( reply_timeout ), "the node did not close the connection" );
    const fc::optional< connection_rejected_message > rejection = peer.rejection();
    BOOST_REQUIRE_MESSAGE( rejection, "the node did not reject the hello" );
    BOOST_CHECK_EQUAL( static_cast< int >( rejection->reason_code.value ), static_cast< int >( code ) );
    BOOST_CHECK_EQUAL( peer.count( connection_accepted_message_type ), 0u );
  }

  /// Requires @p peer's connection to stay open for the quiet period
  static void require_kept( const test_peer& peer )
  {
    fc::usleep( quiet_period );
    BOOST_REQUIRE_MESSAGE( !peer.closed(), "the node closed the connection" );
  }

  /// How many times the node asked @p peer for the item @p hash so far
  static size_t times_requested( const test_peer& peer, const item_hash_t& hash )
  {
    size_t times = 0;
    for( const fetch_items_message& request : peer.received_as< fetch_items_message >() )
      times += std::count( request.items_to_fetch.begin(), request.items_to_fetch.end(), hash );
    return times;
  }

  /// When the node first asked @p peer for the item @p hash; requires that it did
  static fc::time_point first_request_time( const test_peer& peer, const item_hash_t& hash )
  {
    for( const received_message& r : peer.received( fetch_items_message_type ) )
    {
      const fetch_items_message request = r.msg.as< fetch_items_message >();
      if( std::find( request.items_to_fetch.begin(), request.items_to_fetch.end(), hash ) != request.items_to_fetch.end() )
        return r.time;
    }
    BOOST_FAIL( "the node did not ask for the item" );
    return fc::time_point();
  }

  /// Whether the node advertised to @p peer the block item @p hash (a block id or a legacy block message hash)
  static bool block_advertised( const test_peer& peer, const item_hash_t& hash )
  {
    for( const item_ids_inventory_message& inventory : peer.received_as< item_ids_inventory_message >() )
      if( inventory.item_type == block_message_type &&
          std::find( inventory.item_hashes_available.begin(), inventory.item_hashes_available.end(), hash ) != inventory.item_hashes_available.end() )
        return true;
    return false;
  }

  /// @p count transfers of the init miner, their memos @p memo and a number
  std::vector< full_transaction_ptr > transfers( const std::string& memo, size_t count )
  {
    std::vector< full_transaction_ptr > transactions;
    for( size_t i = 0; i < count; ++i )
      transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                              memo + " " + std::to_string( i ), get_default_expiration() ) );
    return transactions;
  }

  static std::vector< item_hash_t > hashes_of( const std::vector< full_transaction_ptr >& transactions )
  {
    std::vector< item_hash_t > hashes;
    for( const full_transaction_ptr& transaction : transactions )
      hashes.push_back( transaction->get_legacy_transaction_message_hash() );
    return hashes;
  }

  /**
   * With block production stopped, takes the pending pool over the fetch gate's @p threshold through the API, with
   * transfers whose memos start with @p tag; false if a block came meanwhile (one that was under way when production
   * stopped), which would have included them
   */
  bool fill_pool_over( uint64_t threshold, const std::string& tag )
  {
    const uint32_t head = get_block_num();
    uint64_t filled = 0;
    for( int i = 0; filled <= threshold; ++i )
    {
      const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                          tag + " filler " + std::to_string( i ), get_default_expiration() );
      schedule_transaction( filler );
      filled += filler->get_transaction_size();
    }
    wait_for_pool_over( threshold, head );
    return get_block_num() == head;
  }

  /// How many transactions the node asked @p peer for in requests that reached it from @p since until @p until
  static size_t transactions_requested( const test_peer& peer, fc::time_point since, fc::time_point until = fc::time_point::maximum() )
  {
    size_t requested = 0;
    for( const received_message& r : peer.received( fetch_items_message_type ) )
      if( r.time >= since && r.time <= until )
      {
        const fetch_items_message request = r.msg.as< fetch_items_message >();
        if( request.item_type == trx_message_type )
          requested += request.items_to_fetch.size();
      }
    return requested;
  }

  fc::thread peer_thread;

private:
  /// The first @p count blocks @p produce makes on a separate node with the genesis the next start_node() will use
  std::vector< block_ptr > generate_on_source( uint32_t count, const std::function< void( witness_fixture& ) >& produce )
  {
    choose_past_genesis();
    std::vector< block_ptr > blocks;
    {
      witness_fixture source;
      source.set_data_dir( ( hive::utilities::temp_directory_path() / "p2p-protocol-chain-source" ).string() );
      source.set_genesis_time( get_genesis_time() );
      source.initialize( 0, {}, {} );
      produce( source );
      blocks = source.get_block_reader().fetch_block_range( 1, count );
      const fc::optional< fc::logging_config > logging_config = source.get_logging_config();
      if( logging_config )
        _source_logging_config = *logging_config;
      test::shut_down( source.theApp );
      source.db = nullptr;
    }
    BOOST_REQUIRE_EQUAL( blocks.size(), count );
    return blocks;
  }

  void choose_past_genesis()
  {
    // far enough in the past for the blocks a case generates to be in the past too
    if( get_genesis_time() == fc::time_point_sec() )
      set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 1200 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  }

  fc::optional< fc::logging_config > _source_logging_config;
};

std::vector< char > garbage( size_t size, char value = '\xff' ) { return std::vector< char >( size, value ); }

/// An address message naming @p endpoint only
address_message address_offer( const fc::ip::endpoint& endpoint )
{
  address_message offer;
  offer.addresses.emplace_back( endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                peer_connection_direction::inbound, firewalled_state::not_firewalled );
  return offer;
}

/// A current_time_request as a raw_connection writes it, which the node answers before a hello
std::vector< char > time_request_frame()
{
  const message request( current_time_request_message( fc::time_point::now() ) );
  return raw_connection::frame( request.size, request.msg_type, request.data );
}

/// Connects @p count raw connections to @p node with the key exchange, one after another, from @p local_address (another
/// loopback address stands in for another host) unless it is empty, and returns those the node took on; the others it
/// closed at accept, so their key exchange failed. Every tenth connection, each one taken on and still open sends a
/// time request, which keeps the handshake inactivity timeout from closing it.
std::vector< std::unique_ptr< raw_connection > > connect_without_hello( fc::thread& thread, const fc::ip::endpoint& node, size_t count,
                                                                        const std::string& local_address = "" )
{
  std::vector< std::unique_ptr< raw_connection > > taken_on;
  for( size_t i = 0; i < count; ++i )
  {
    auto connection = std::make_unique< raw_connection >( thread );
    try
    {
      connection->connect_secure( node, local_address );
      taken_on.push_back( std::move( connection ) );
    }
    catch( const fc::exception& )
    {
      // closed at accept: the node sent no key
    }
    if( i % 10 == 9 )
      for( const auto& held : taken_on )
        if( !held->closed() )
        {
          try
          {
            held->write( time_request_frame() );
          }
          catch( const fc::exception& )
          {
            // the node closed it since closed() was read
          }
        }
  }
  return taken_on;
}

/// Loopback address 127.0.0.@p n, which stands in for host n
std::string loopback_host( size_t n ) { return "127.0.0." + std::to_string( n ); }

/// Fills the node's places for inbound connections that have sent no hello from hosts 1, 2, ... (loopback_host()), as
/// many from each as the per-host limit takes, and returns them, the oldest first
std::vector< std::unique_ptr< raw_connection > > fill_pre_hello_places( fc::thread& thread, const fc::ip::endpoint& node )
{
  std::vector< std::unique_ptr< raw_connection > > held;
  const size_t hosts = GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS / GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST;
  for( size_t host = 1; host <= hosts; ++host )
    for( auto& connection : connect_without_hello( thread, node, GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST, loopback_host( host ) ) )
      held.push_back( std::move( connection ) );
  BOOST_REQUIRE_EQUAL( held.size(), size_t( GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS ) );
  return held;
}

block_ptr with_bad_signature( const block_ptr& block )
{
  hive::chain::signed_block copy = block->get_block();
  copy.witness_signature = fc::ecc::private_key::generate().sign_compact( fc::sha256::hash( std::string( "not this block" ) ) );
  return hive::chain::full_block_type::create_from_signed_block( copy );
}

/// A copy of @p block at @p timestamp, signed with @p key (the key of its producer, for a block that only fails when applied)
block_ptr with_timestamp( const block_ptr& block, fc::time_point_sec timestamp, const fc::ecc::private_key& key )
{
  hive::chain::signed_block copy = block->get_block();
  copy.timestamp = timestamp;
  return hive::chain::full_block_type::create_from_block_header_and_transactions( copy, block->get_full_transactions(), &key );
}

/// A copy of @p block with the same header, and so the same id, whose body doesn't match the header's transaction_merkle_root
block_ptr with_corrupted_body( const block_ptr& block )
{
  hive::chain::signed_block copy = block->get_block();
  copy.transactions.emplace_back();
  copy.transactions.back().ref_block_num = 1;
  const block_ptr corrupted = hive::chain::full_block_type::create_from_signed_block( copy );
  BOOST_REQUIRE( corrupted->get_block_id() == block->get_block_id() );
  return corrupted;
}

/// An id of block number @p num that names no real block (the number is the first 4 bytes of an id)
block_id_type fake_block_id( uint32_t num, const std::string& salt )
{
  block_id_type id = fc::ripemd160::hash( salt );
  id._hash[ 0 ] = fc::endian_reverse_u32( num );
  return id;
}

/**
 * Holds the chain's write thread inside the application of block @p block_num until open() (or destruction), as a
 * plugin applying backpressure (HAF's block buffer) does: the p2p thread keeps running, but nothing the node hands
 * the chain completes. While it holds, nothing may wait for the chain's read lock.
 */
class chain_stall
{
public:
  chain_stall( hive::chain::database& db, hive::plugins::chain::chain_plugin& chain, uint32_t block_num )
  {
    // the handler owns the state: the write thread, woken by open(), still uses it after the stall may be gone
    _connection = db.add_pre_apply_block_handler( [state = _state, block_num]( const hive::chain::block_notification& note )
    {
      if( note.block_num != block_num )
        return;
      std::unique_lock< std::mutex > lock( state->mutex );
      state->holding = true;
      state->released.wait( lock, [&]() { return state->open; } );
      state->holding = false;
    }, chain, 0 );
  }
  ~chain_stall()
  {
    open();
    hive::utilities::disconnect_signal( _connection );
  }

  /// whether the write thread is held now
  bool holding() const { std::lock_guard< std::mutex > guard( _state->mutex ); return _state->holding; }

  void open()
  {
    {
      std::lock_guard< std::mutex > guard( _state->mutex );
      _state->open = true;
    }
    _state->released.notify_all();
  }

private:
  struct state
  {
    std::mutex mutex;
    std::condition_variable released;
    bool holding = false;
    bool open = false;
  };
  const std::shared_ptr< state > _state = std::make_shared< state >();
  hive::chain::database::signal_connection_ptr _connection;
};

/**
 * Holds the node's thread, from arm() until open(), when it next logs that a peer became active (node_impl::
 * move_peer_to_active_list()): the thread then waits as one waiting for a lock does, while the chain's threads go on.
 * Installed on the "sync" logger, which only the node's thread writes to and which logs nothing below warn by default,
 * so it is added while no call iterates over the logger's appenders.
 */
class p2p_thread_hold : public fc::appender
{
public:
  void log( const fc::log_message& m ) override
  {
    if( m.get_format().rfind( "New peer is connected", 0 ) != 0 )
      return;
    std::unique_lock< std::mutex > lock( _mutex );
    if( !_armed )
      return;
    _armed = false;
    _holding = true;
    _released.wait( lock, [this]() { return _open; } );
    _holding = false;
  }

  void arm() { std::lock_guard< std::mutex > guard( _mutex ); _armed = true; }

  /// whether the node's thread is held now
  bool holding() const { std::lock_guard< std::mutex > guard( _mutex ); return _holding; }

  void open()
  {
    {
      std::lock_guard< std::mutex > guard( _mutex );
      _open = true;
    }
    _released.notify_all();
  }

private:
  mutable std::mutex _mutex;
  std::condition_variable _released;
  bool _armed = false;
  bool _holding = false;
  bool _open = false;
};

/**
 * Another hived node, without a witness, in its own data directory, with the genesis and logging it is given. It
 * accepts no connection and tells no peer of others, so it reaches only the node it is told to connect to. Stop it with
 * stop() before its data directory goes.
 */
struct second_node : public witness_fixture
{
  second_node( const fc::path& data_dir, fc::time_point_sec genesis, const fc::optional< fc::logging_config >& logging )
  {
    set_data_dir( data_dir.string() );
    set_genesis_time( genesis );
    set_logging_config( logging );
    initialize( 0, {}, {}, { config_line_t( { "p2p-parameters",
      { R"({"listen_endpoint":"127.0.0.1:0","accept_incoming_connections":false,"peer_advertising_disabled":true})" } } ) } );
  }

  void stop()
  {
    test::shut_down( theApp );
    db = nullptr; // prevent fixture destructor from accessing database after it was closed
  }

  p2p_plugin& p2p() { return theApp.get_plugin< p2p_plugin >(); }

  block_id_type head_block_id()
  {
    block_id_type head;
    db->with_read_lock( [&]() { head = db->head_block_id(); } );
    return head;
  }
};

/**
 * Another hived node, without a witness, in the data directory it is given, with the genesis and logging it is given,
 * that accepts connections and tells no peer of others. Its data directory is not cleared when it starts or stops, so
 * another one started there, its peer database included, is the same node restarted. Stop it with stop() before its
 * data directory goes.
 */
struct restartable_node : public witness_fixture
{
  restartable_node( const fc::path& data_dir, fc::time_point_sec genesis, const fc::optional< fc::logging_config >& logging )
    : witness_fixture( false )
  {
    set_data_dir( data_dir.string() );
    set_genesis_time( genesis );
    set_logging_config( logging );
    initialize( 0, {}, {}, { config_line_t( { "p2p-parameters",
      { R"({"listen_endpoint":"127.0.0.1:0","accept_incoming_connections":true,"peer_advertising_disabled":true})" } } ) } );
  }

  void stop()
  {
    test::shut_down( theApp );
    db = nullptr; // prevent fixture destructor from accessing database after it was closed
  }

  fc::ip::endpoint endpoint() { return theApp.get_plugin< p2p_plugin >().get_info()[ "listening_on" ].as< fc::ip::endpoint >(); }

  block_id_type head_block_id()
  {
    block_id_type head;
    db->with_read_lock( [&]() { head = db->head_block_id(); } );
    return head;
  }
};

/// The labels of the write requests the chain's writer served, in the order it served them
class write_order
{
public:
  void record( const std::string& label ) { std::lock_guard< std::mutex > guard( _mutex ); _served.push_back( label ); }

  size_t size() const { std::lock_guard< std::mutex > guard( _mutex ); return _served.size(); }

  /// where among the served requests @p label is; requires that it was served
  size_t position( const std::string& label ) const
  {
    std::lock_guard< std::mutex > guard( _mutex );
    const auto found = std::find( _served.begin(), _served.end(), label );
    BOOST_REQUIRE_MESSAGE( found != _served.end(), label << " was not served" );
    return size_t( found - _served.begin() );
  }

private:
  mutable std::mutex _mutex;
  std::vector< std::string > _served;
};

/// A transaction handed to the chain's write queue from @p sender, recorded in a write_order as @p label when served
class recorded_transaction : public hive::chain::transaction_flow_control
{
public:
  recorded_transaction( const full_transaction_ptr& transaction, const std::string& sender, const std::string& label, write_order& order )
    : transaction_flow_control( transaction ), _label( label ), _order( order )
  {
    set_sender( sender );
  }

  void on_worker_done( appbase::application& app ) const override
  {
    _order.record( _label );
    transaction_flow_control::on_worker_done( app );
  }

private:
  const std::string _label;
  write_order& _order;
};

/// A block generation request, recorded in a write_order as "block" when served, whether or not it produced a block
class recorded_block_request : public hive::chain::generate_block_flow_control
{
public:
  recorded_block_request( fc::time_point_sec timestamp, const hive::protocol::account_name_type& witness,
                          const fc::ecc::private_key& key, write_order& order )
    : generate_block_flow_control( timestamp, witness, key, 0 ), _order( order ) {}

  void on_worker_done( appbase::application& app ) const override
  {
    _order.record( "block" );
    generate_block_flow_control::on_worker_done( app );
  }

private:
  write_order& _order;
};

/// Whether a compressed_block_message names a compression dictionary (see core_messages.cpp)
bool compressed_with_dictionary( const message& m )
{
  BOOST_REQUIRE_EQUAL( m.msg_type, static_cast< uint32_t >( compressed_block_message_type ) );
  BOOST_REQUIRE_GT( m.data.size(), 2u );
  return ( m.data[ 0 ] & 0x40 ) != 0;
}

/// Listens at @p address on a free port and holds every connection it accepts without sending or reading anything, like
/// a node that never does its part of the key exchange; counts them
class silent_listener
{
public:
  silent_listener( fc::thread& thread, const std::string& address ) : _thread( thread )
  {
    _thread.async( [&]()
    {
      _server.set_reuse_address();
      _server.listen( fc::ip::endpoint( fc::ip::address( address ), 0 ) );
      _endpoint = _server.get_local_endpoint();
      _accept_task = fc::async( [this]()
      {
        while( true )
        {
          auto socket = std::make_unique< fc::tcp_socket >();
          try
          {
            _server.accept( *socket );
          }
          catch( const fc::canceled_exception& )
          {
            throw;
          }
          catch( const fc::exception& )
          {
            return; // the server closed
          }
          _sockets.push_back( std::move( socket ) );
          ++_accepted;
        }
      }, "silent_listener accept" );
    } ).wait();
  }

  ~silent_listener()
  {
    _thread.async( [this]()
    {
      _server.close();
      if( _accept_task.valid() && !_accept_task.ready() )
        _accept_task.cancel_and_wait( __FUNCTION__ );
      for( const std::unique_ptr< fc::tcp_socket >& socket : _sockets )
        socket->close();
      _sockets.clear();
    } ).wait();
  }

  uint16_t port() const { return _endpoint.port(); }
  size_t accepted() const { return _accepted; }

private:
  fc::thread& _thread;
  fc::tcp_server _server;
  fc::ip::endpoint _endpoint;
  fc::future< void > _accept_task;
  std::vector< std::unique_ptr< fc::tcp_socket > > _sockets;
  std::atomic< size_t > _accepted = 0;
};

/// A node id of no peer, made of @p n
node_id_t made_up_node_id( uint32_t n )
{
  node_id_t id;
  id.data[ 0 ] = 2;
  memcpy( id.data + 1, &n, sizeof( n ) );
  return id;
}

/// A check request asking the node to dial @p endpoint
check_firewall_message check_of( const fc::ip::endpoint& endpoint, const node_id_t& node_id )
{
  check_firewall_message check;
  check.node_id = node_id;
  check.endpoint_to_check = endpoint;
  return check;
}

/// The node's record of @p endpoint, if its peer database holds one
fc::optional< potential_peer_record > record_of( p2p_plugin& p2p, const fc::ip::endpoint& endpoint )
{
  for( const potential_peer_record& record : p2p.get_potential_peers() )
    if( record.endpoint == endpoint )
      return record;
  return {};
}

/// Has @p peer reject the node's hello
void reject_hello_of_node( test_peer& peer, rejection_reason_code code )
{
  peer.on( hello_message_type, [code]( test_peer& self, const message& )
  {
    self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(), code, "rejected by the test" ) );
  } );
}

/// A loopback endpoint nobody listens at now
fc::ip::endpoint unused_loopback_endpoint()
{
  fc::tcp_server server;
  server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
  return server.get_local_endpoint();
}

/// A fresh data directory @p name whose peers.json holds a record of each of @p endpoints: verified, with
/// @p failed_dials failed dials since, and dialed just now with many failures, so the connect loop leaves it to add_node()
std::string data_dir_with_verified_records( const std::string& name, const std::vector< fc::ip::endpoint >& endpoints,
                                            uint32_t failed_dials )
{
  const fc::path data_dir = hive::utilities::temp_directory_path() / name;
  fc::remove_all( data_dir );
  fc::create_directories( data_dir / "p2p" );
  std::vector< potential_peer_record > records;
  for( const fc::ip::endpoint& endpoint : endpoints )
  {
    potential_peer_record record( endpoint, fc::time_point::now(), last_connection_failed );
    record.last_connection_attempt_time = fc::time_point::now();
    record.last_failed_time = record.last_connection_attempt_time;
    record.number_of_successful_connection_attempts = 1;
    record.number_of_failed_connection_attempts = 1000;
    record_verified_connection( record );
    record.number_of_failed_dials_since_verified = failed_dials;
    records.push_back( record );
  }
  fc::json::save_to_file( records, data_dir / "p2p" / "peers.json" );
  return data_dir.string();
}

} // namespace

// Disabled by default: the suite has its own CI job (plugin_test_p2p_protocol) and runs only when named,
// e.g. --run_test=p2p_protocol_tests, so plugin_test_api's --run_test=!witness_tests leaves it out
BOOST_FIXTURE_TEST_SUITE( p2p_protocol_tests, p2p_protocol_fixture, * boost::unit_test::disabled() )

// ---------------------------------------------------------------------------------------------------------
// A. Connection setup and handshake
// ---------------------------------------------------------------------------------------------------------

/// A1: an inbound connection goes through the key exchange, both hellos, connection_accepted and the address
/// exchange, then the node asks for block ids and lists the peer. The node's hello is signed over the shared
/// secret and carries the chain id, its node id, its head and its compression dictionary.
BOOST_AUTO_TEST_CASE( inbound_handshake_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "inbound peer" );
    connect_active( *peer );

    const std::vector< received_message > messages = peer->received();
    const auto position = [&]( uint32_t type )
    {
      return std::find_if( messages.begin(), messages.end(), [&]( const received_message& r ) { return r.msg.msg_type == type; } ) - messages.begin();
    };
    BOOST_CHECK_EQUAL( messages.front().msg.msg_type, static_cast< uint32_t >( hello_message_type ) );
    BOOST_CHECK_LT( position( hello_message_type ), position( connection_accepted_message_type ) );
    BOOST_CHECK_LT( position( connection_accepted_message_type ), position( fetch_blockchain_item_ids_message_type ) );
    BOOST_CHECK_LT( position( address_request_message_type ), position( fetch_blockchain_item_ids_message_type ) );
    BOOST_CHECK_LT( position( address_message_type ), messages.size() );
    BOOST_CHECK_EQUAL( peer->count( connection_accepted_message_type ), 1u );

    const hello_message hello = *peer->node_hello();
    fc::sha256::encoder encoder;
    const fc::sha512 secret = peer->shared_secret();
    encoder.write( secret.data(), sizeof( secret ) );
    BOOST_CHECK( fc::ecc::public_key( hello.signed_shared_secret, encoder.result() ).serialize() == hello.node_public_key );
    BOOST_CHECK_EQUAL( hello.core_protocol_version, static_cast< uint32_t >( GRAPHENE_NET_PROTOCOL_VERSION ) );
    BOOST_CHECK_EQUAL( hello.inbound_port, node_endpoint().port() );
    BOOST_CHECK( hello.user_data[ "chain_id" ].as< chain_id_type >() == db->get_chain_id() );
    BOOST_CHECK( hello.user_data.contains( "node_id" ) );
    BOOST_CHECK_EQUAL( hello.user_data[ "last_known_block_number" ].as< uint32_t >(), get_block_num() );
    const std::optional< uint8_t > dictionary = hive::chain::get_last_available_zstd_compression_dictionary_number();
    BOOST_REQUIRE( dictionary );
    BOOST_CHECK_EQUAL( hello.user_data[ "last_available_zstd_compression_dictionary_number" ].as< uint32_t >(), *dictionary );
    // so the peer may keep more than one transaction request outstanding with the node
    BOOST_CHECK( hello.user_data.contains( GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES ) &&
                 hello.user_data[ GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES ].as_bool() );
    BOOST_CHECK( hello.user_data.contains( GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME ) &&
                 hello.user_data[ GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME ].as_bool() );
    // the node sends the legacy hello too, for peers that predate the IPv6-aware messages
    BOOST_CHECK_EQUAL( peer->count( legacy_hello_message_type ), 1u );

    BOOST_CHECK( wait_until( [&]() { return node_lists( *peer ); }, reply_timeout ) );
    require_kept( *peer );
  } );
}

/// A2: the node dials a listening peer it is given with add_node() and completes the same handshake
BOOST_AUTO_TEST_CASE( outbound_handshake_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "listening peer" );
    const fc::ip::endpoint listening = peer->listen();
    p2p().add_node( listening );
    // the connect loop may only run on its next 10 s tick
    BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_CHECK_EQUAL( peer->count( connection_accepted_message_type ), 1u );
    const hello_message hello = *peer->node_hello();
    BOOST_CHECK_EQUAL( hello.inbound_port, node_endpoint().port() );
    BOOST_CHECK( wait_until( [&]() { return node_lists( *peer ); }, reply_timeout ) );
    require_kept( *peer );
  } );
}

/// A3: a peer that sends only the legacy hello is accepted and gets legacy address messages; a peer that
/// sends both hellos has the legacy one ignored (a second hello would be a protocol error)
BOOST_AUTO_TEST_CASE( legacy_hello_test )
{
  start_node();
  run( [&]()
  {
    auto legacy = make_peer( "legacy peer" );
    legacy->hello().hello_form = hello_options::form::legacy;
    connect_active( *legacy );
    BOOST_CHECK_EQUAL( legacy->count( connection_accepted_message_type ), 1u );
    BOOST_CHECK( legacy->wait_for( legacy_address_message_type, reply_timeout ) );
    BOOST_CHECK_EQUAL( legacy->count( address_message_type ), 0u );

    auto both = make_peer( "peer sending both hellos" );
    both->hello().hello_form = hello_options::form::both;
    connect_active( *both );
    BOOST_CHECK_EQUAL( both->count( connection_accepted_message_type ), 1u );
    BOOST_CHECK( both->wait_for( address_message_type, reply_timeout ) );

    require_kept( *legacy );
    require_kept( *both );
    BOOST_CHECK( node_lists( *legacy ) );
    BOOST_CHECK( node_lists( *both ) );
  } );
}

/// A4: a hello signed with a key other than the one it names is rejected as invalid
BOOST_AUTO_TEST_CASE( invalid_hello_signature_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "forging peer" );
    peer->hello().signing_key = fc::ecc::private_key::generate();
    peer->connect( node_endpoint() );
    require_rejected( *peer, rejection_reason_code::invalid_hello_message );
    require_closed_with( *peer, "Invalid signature in hello message" );
  } );
}

/// A5: protocol versions below the minimum are rejected as too old; the minimum and newer versions are accepted
BOOST_AUTO_TEST_CASE( protocol_version_test )
{
  start_node();
  run( [&]()
  {
    auto too_old = make_peer( "too old peer" );
    too_old->hello().core_protocol_version = GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION - 1;
    too_old->connect( node_endpoint() );
    require_rejected( *too_old, rejection_reason_code::client_too_old );

    auto oldest = make_peer( "oldest accepted peer" );
    oldest->hello().core_protocol_version = GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION;
    connect_active( *oldest );

    auto newer = make_peer( "newer peer" );
    newer->hello().core_protocol_version = GRAPHENE_NET_PROTOCOL_VERSION + 1;
    connect_active( *newer );

    require_kept( *oldest );
    require_kept( *newer );
  } );
}

/// A6: a hello for another chain, or for no chain at all, is rejected as different_chain
BOOST_AUTO_TEST_CASE( different_chain_test )
{
  start_node();
  run( [&]()
  {
    auto other = make_peer( "other chain peer" );
    other->hello().chain_id = chain_id_type( fc::sha256::hash( std::string( "another chain" ) ) );
    other->connect( node_endpoint() );
    require_rejected( *other, rejection_reason_code::different_chain );

    auto none = make_peer( "chainless peer" );
    none->hello().chain_id.reset();
    none->connect( node_endpoint() );
    require_rejected( *none, rejection_reason_code::different_chain );
  } );
}

/// A dialed peer whose hello is refused as different_chain has its record counted as rejected, one failed attempt and
/// one failed dial, the close counting nothing more; refusing an inbound connection's hello changes no record
BOOST_AUTO_TEST_CASE( different_chain_refusal_counts_a_rejected_dial_test )
{
  start_node();
  run( [&]()
  {
    const chain_id_type another_chain( fc::sha256::hash( std::string( "another chain" ) ) );

    const std::string records_before = fc::json::to_string( p2p().get_potential_peers() );
    auto inbound = make_peer( "inbound peer on another chain" );
    inbound->hello().chain_id = another_chain;
    inbound->connect( node_endpoint() );
    require_rejected( *inbound, rejection_reason_code::different_chain );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    BOOST_CHECK_EQUAL( fc::json::to_string( p2p().get_potential_peers() ), records_before );

    auto dialed = make_peer( "dialed peer on another chain" );
    dialed->hello().chain_id = another_chain;
    const fc::ip::endpoint endpoint = dialed->listen();
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return dialed->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( dialed->wait_closed( reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
    BOOST_REQUIRE( record );
    BOOST_CHECK( record->last_connection_disposition == last_connection_rejected );
    BOOST_CHECK_EQUAL( record->number_of_failed_connection_attempts, 1u );
    BOOST_CHECK_EQUAL( record->number_of_failed_dials_since_verified, 1u );
  } );
}

/// A7: the node id a hello carries is not signed and names no node: a hello carrying the node's own node id with a key
/// other than the node's is accepted. A hello carrying the node's key and a node id of its own comes from a node that
/// shares the key and is refused (see node_sharing_the_key_refused_not_taken_for_self_test); only a dial that reaches
/// the node itself, see the next case, carries both and ends in connected_to_self
BOOST_AUTO_TEST_CASE( own_node_id_with_another_key_test )
{
  const fc::ecc::private_key node_key = fc::ecc::private_key::generate();
  start_node( R"("private_key":)" + fc::json::to_string( fc::variant( node_key ) ) );
  run( [&]()
  {
    auto probe = make_peer( "probe" );
    connect_active( *probe );
    const node_id_t node_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    BOOST_REQUIRE( probe->node_hello()->node_public_key == node_id_t( node_key.get_public_key().serialize() ) );

    auto mirror = make_peer( "peer naming the node's id" );
    mirror->hello().node_id = node_id;
    connect_active( *mirror );

    auto own_key = make_peer( "peer with the node's key and an id of its own" );
    own_key->hello().key = node_key;
    BOOST_REQUIRE( own_key->node_id() != node_id );
    own_key->connect( node_endpoint() );
    require_rejected( *own_key, rejection_reason_code::unspecified );

    require_kept( *probe );
    require_kept( *mirror );
    BOOST_CHECK( node_lists( *mirror ) );
  } );
}

/// A dial that reaches the node itself at an endpoint it doesn't know as its own (0.0.0.0, which the socket reports as
/// the loopback address) ends in connected_to_self, and the record of the endpoint dialed is gone
BOOST_AUTO_TEST_CASE( dial_reaching_self_erases_its_record_test )
{
  start_node();
  run( [&]()
  {
    const fc::ip::endpoint self( fc::ip::address( "0.0.0.0" ), node_endpoint().port() );
    p2p().add_node( self );
    BOOST_REQUIRE( record_of( p2p(), self ) );
    BOOST_CHECK_MESSAGE( wait_until( [&]() { return !record_of( p2p(), self ); }, fc::seconds( 30 ) ), "the node keeps the record" );
    fc::usleep( quiet_period );
    BOOST_CHECK( !record_of( p2p(), self ) );
    BOOST_CHECK_EQUAL( number_of_connections(), 0u );
  } );
}

namespace
{
  /// counts the warnings that a peer uses the node's key
  class shared_node_key_warning_catcher : public fc::appender
  {
  public:
    void log( const fc::log_message& m ) override
    {
      if( m.get_format().find( "uses this node's key" ) != std::string::npos )
        ++_count;
    }

    uint32_t count() const { return _count; }

  private:
    std::atomic< uint32_t > _count = 0;
  };
}

/// Nodes that share a key are two nodes: hellos with the node's key and node ids of their own, from two peers that dial
/// the node, are refused with a rejection a dialer counts as a failure (not connected_to_self or already_connected),
/// whose reason says each node needs its own key, and one warning is logged for both.  A peer the node dials that
/// carries the node's key and its own node id, and answers the node's hello with connected_to_self, is refused as well,
/// and the endpoint is not taken for the node's own: its record stays in the peer database
BOOST_AUTO_TEST_CASE( node_sharing_the_key_refused_not_taken_for_self_test )
{
  const fc::ecc::private_key node_key = fc::ecc::private_key::generate();
  start_node( R"("private_key":)" + fc::json::to_string( fc::variant( node_key ) ) );
  run( [&]()
  {
    const auto catcher = fc::shared_ptr< shared_node_key_warning_catcher >( new shared_node_key_warning_catcher() );
    fc::logger logger = fc::logger::get( "p2p" );
    const fc::log_level level = logger.get_log_level();
    if( !logger.is_enabled( fc::log_level::warn ) )
      logger.set_log_level( fc::log_level::warn );
    logger.add_appender( catcher );
    BOOST_SCOPE_EXIT( &logger, &catcher, level ) { logger.remove_appender( catcher ); logger.set_log_level( level ); } BOOST_SCOPE_EXIT_END

    for( int i = 0; i < 2; ++i )
    {
      auto sharing = make_peer( "node " + std::to_string( i ) + " sharing the node's key" );
      sharing->hello().key = node_key;
      sharing->connect( node_endpoint() );
      require_rejected( *sharing, rejection_reason_code::unspecified );
      BOOST_CHECK( sharing->rejection()->reason_string.find( "each node needs a key of its own" ) != std::string::npos );
    }

    auto dialed = make_peer( "dialed node sharing the node's key" );
    dialed->hello().key = node_key;
    reject_hello_of_node( *dialed, rejection_reason_code::connected_to_self );
    const fc::ip::endpoint endpoint = dialed->listen();
    p2p().add_node( endpoint );
    BOOST_REQUIRE( record_of( p2p(), endpoint ) );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return dialed->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( dialed->wait_closed( reply_timeout ) );
    BOOST_REQUIRE_MESSAGE( dialed->rejection(), "the node did not reject the hello" );
    BOOST_CHECK_EQUAL( static_cast< int >( dialed->rejection()->reason_code.value ), static_cast< int >( rejection_reason_code::unspecified ) );
    fc::usleep( quiet_period );
    BOOST_CHECK_MESSAGE( record_of( p2p(), endpoint ), "the node took the endpoint for its own" );
    BOOST_CHECK_EQUAL( catcher->count(), 1u );
    BOOST_CHECK_EQUAL( number_of_connections(), 0u );
  } );
}

/// A completed handshake clears the failure time an earlier rejection left in the dialed peer's record, as it clears
/// its failure count
BOOST_AUTO_TEST_CASE( completed_handshake_clears_failure_time_test )
{
  const uint32_t retry = 2;
  start_node( R"("peer_connection_retry_timeout":)" + std::to_string( retry ) );
  run( [&]()
  {
    auto rejecting = make_peer( "rejecting peer" );
    reject_hello_of_node( *rejecting, rejection_reason_code::not_accepting_connections );
    const fc::ip::endpoint endpoint = rejecting->listen();
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return rejecting->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( rejecting->wait_closed( reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->last_failed_time && record->number_of_failed_connection_attempts != 0;
    }, reply_timeout ) );
    rejecting.reset();

    auto again = make_peer( "peer listening again" );
    again->listen( endpoint.port() );
    BOOST_REQUIRE_MESSAGE( again->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 2 * retry + GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC + 10 ) ),
                           "the node did not dial the peer again" );
    BOOST_CHECK( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->last_connection_disposition == last_connection_succeeded && record->number_of_failed_connection_attempts == 0 &&
             !record->last_failed_time;
    }, reply_timeout ) );
  } );
}

/// A dial that completes the key exchange and is then rejected leaves the record unverified, the key exchange counted;
/// a dial completing the hello exchange verifies it, and its close without a failure keeps it verified and keeps the
/// failed dials
BOOST_AUTO_TEST_CASE( key_exchange_alone_verifies_no_record_test )
{
  const uint32_t retry = 2;
  start_node( R"("peer_connection_retry_timeout":)" + std::to_string( retry ) );
  run( [&]()
  {
    auto rejecting = make_peer( "peer rejecting the node's hello" );
    reject_hello_of_node( *rejecting, rejection_reason_code::not_accepting_connections );
    const fc::ip::endpoint endpoint = rejecting->listen();
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return rejecting->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( rejecting->wait_closed( reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->number_of_failed_connection_attempts != 0;
    }, reply_timeout ) );
    const potential_peer_record rejected = *record_of( p2p(), endpoint );
    BOOST_CHECK_GE( rejected.number_of_successful_connection_attempts, 1u );
    BOOST_CHECK( !is_verified( rejected ) );
    BOOST_CHECK_GE( rejected.number_of_failed_dials_since_verified, 1u );
    rejecting.reset();

    auto again = make_peer( "peer listening again" );
    again->listen( endpoint.port() );
    BOOST_REQUIRE_MESSAGE( again->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 2 * retry + GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC + 10 ) ),
                           "the node did not dial the peer again" );
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && is_verified( *record );
    }, reply_timeout ) );
    const uint32_t failed_dials = record_of( p2p(), endpoint )->number_of_failed_dials_since_verified;
    BOOST_CHECK_GE( failed_dials, 1u );

    again->send( closing_connection_message( "bye" ) );
    again->close();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
    BOOST_REQUIRE( record );
    BOOST_CHECK( is_verified( *record ) );
    BOOST_CHECK_EQUAL( record->number_of_failed_dials_since_verified, failed_dials );
  } );
}

/// Connections of the node's that complete the hello exchange and are closed without a failure (the peer sends a
/// closing message), again and again, keep the record verified and its failed dials where they were: verified with
/// GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS - 1 failed dials since, the record counts as unverified after one more
BOOST_AUTO_TEST_CASE( polite_closes_keep_the_failed_dials_test )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint endpoint = unused_loopback_endpoint();
  set_data_dir( data_dir_with_verified_records( "p2p-protocol-polite-closes", { endpoint }, limit - 1 ) );
  // a retry timeout long enough that only add_node() dials the endpoint
  start_node( R"("peer_connection_retry_timeout":600)" );
  run( [&]()
  {
    for( int i = 0; i < 3; ++i )
    {
      auto peer = make_peer( "peer closing politely " + std::to_string( i ) );
      peer->listen( endpoint.port() );
      p2p().add_node( endpoint );
      BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );
      peer->send( closing_connection_message( "bye" ) );
      peer->close();
      BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      BOOST_REQUIRE( record );
      BOOST_CHECK( is_verified( *record ) );
      BOOST_CHECK_EQUAL( record->number_of_failed_dials_since_verified, limit - 1 );
    }

    p2p().add_node( endpoint );
    BOOST_CHECK_MESSAGE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->number_of_failed_dials_since_verified >= limit;
    }, fc::seconds( 30 ) ), "the refused dial was not counted as a failed dial" );
    BOOST_CHECK( !is_verified( *record_of( p2p(), endpoint ) ) );
  } );
}

/// An active connection of the node's held for verified_peer_refresh_interval has its record verified again by the
/// periodic refresh, its failed dials cleared
BOOST_AUTO_TEST_CASE( active_dial_refreshed_periodically_test )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint endpoint = unused_loopback_endpoint();
  set_data_dir( data_dir_with_verified_records( "p2p-protocol-periodic-refresh", { endpoint }, limit - 1 ) );
  start_node( R"("verified_peer_refresh_interval":2)" );
  run( [&]()
  {
    auto peer = make_peer( "peer staying connected" );
    peer->listen( endpoint.port() );
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && is_verified( *record );
    }, reply_timeout ) );
    const fc::time_point_sec verified_at_hello = record_of( p2p(), endpoint )->last_verified_time;
    BOOST_CHECK_EQUAL( record_of( p2p(), endpoint )->number_of_failed_dials_since_verified, limit - 1 );

    BOOST_CHECK_MESSAGE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->number_of_failed_dials_since_verified == 0 && record->last_verified_time > verified_at_hello;
    }, fc::seconds( 30 ) ), "the record of the active connection was not refreshed" );
    BOOST_CHECK( node_lists( *peer ) );
  } );
}

/// A dial of the node's that completes the hello exchange and is then closed for a failure (the peer drops it without
/// a closing message) verifies the record no further and counts as a failed dial: verified with
/// GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS - 1 failed dials since, the record counts as unverified after it
BOOST_AUTO_TEST_CASE( connection_closed_by_failure_counts_a_failed_dial_test )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint endpoint = unused_loopback_endpoint();
  set_data_dir( data_dir_with_verified_records( "p2p-protocol-closed-by-failure", { endpoint }, limit - 1 ) );
  start_node();
  run( [&]()
  {
    BOOST_REQUIRE( record_of( p2p(), endpoint ) && is_verified( *record_of( p2p(), endpoint ) ) );
    auto peer = make_peer( "peer dropping the node's connection after the handshake" );
    peer->listen( endpoint.port() );
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );
    peer->close();
    BOOST_CHECK_MESSAGE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->number_of_failed_dials_since_verified >= limit;
    }, reply_timeout ), "the close was not counted as a failed dial" );
    const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
    BOOST_REQUIRE( record );
    BOOST_CHECK( !is_verified( *record ) );
    BOOST_CHECK( record->last_verified_time == fc::time_point_sec() );
  } );
}

/// A listener that completes the key exchange with the node's dial and closes before any hello, and a dial the
/// endpoint refuses, each count a failed dial: a record verified with GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS - 1
/// failed dials since counts as unverified after it
BOOST_AUTO_TEST_CASE( key_exchange_then_close_and_refused_dial_count_failed_dials_test )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint closing_endpoint = unused_loopback_endpoint();
  const fc::ip::endpoint refusing_endpoint = unused_loopback_endpoint();
  set_data_dir( data_dir_with_verified_records( "p2p-protocol-failed-dials", { closing_endpoint, refusing_endpoint }, limit - 1 ) );
  start_node();
  run( [&]()
  {
    const auto counted_out = [&]( const fc::ip::endpoint& endpoint )
    {
      return wait_until( [&]()
      {
        const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
        return record && record->number_of_failed_dials_since_verified >= limit;
      }, fc::seconds( 30 ) );
    };
    for( const fc::ip::endpoint& endpoint : { closing_endpoint, refusing_endpoint } )
      BOOST_REQUIRE( record_of( p2p(), endpoint ) && is_verified( *record_of( p2p(), endpoint ) ) );

    auto closing = make_peer( "peer closing after the key exchange" );
    closing->hello().count = 0;
    closing->listen( closing_endpoint.port() );
    p2p().add_node( closing_endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return closing->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    closing->close();
    BOOST_CHECK_MESSAGE( counted_out( closing_endpoint ), "the close after the key exchange was not counted as a failed dial" );
    BOOST_CHECK( !is_verified( *record_of( p2p(), closing_endpoint ) ) );

    p2p().add_node( refusing_endpoint );
    BOOST_CHECK_MESSAGE( counted_out( refusing_endpoint ), "the refused dial was not counted as a failed dial" );
    BOOST_CHECK( !is_verified( *record_of( p2p(), refusing_endpoint ) ) );
  } );
}

/// An already_connected rejection (@p code) of the node's dial is an expected outcome, no failed dial: a record verified
/// with GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS - 1 failed dials since stays verified, the count where it was
void check_expected_rejection_counts_no_failed_dial( p2p_protocol_fixture& fixture, rejection_reason_code code, const std::string& name )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint endpoint = unused_loopback_endpoint();
  fixture.set_data_dir( data_dir_with_verified_records( name, { endpoint }, limit - 1 ) );
  fixture.start_node();
  fixture.run( [&]()
  {
    auto rejecting = fixture.make_peer( "peer rejecting the node's hello as expected" );
    reject_hello_of_node( *rejecting, code );
    rejecting->listen( endpoint.port() );
    fixture.p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return rejecting->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( rejecting->wait_closed( reply_timeout ) );
    // the close records its reason in the record
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( fixture.p2p(), endpoint );
      return record && record->last_error.valid();
    }, reply_timeout ) );
    const potential_peer_record record = *record_of( fixture.p2p(), endpoint );
    BOOST_CHECK_EQUAL( record.number_of_failed_dials_since_verified, limit - 1 );
    BOOST_CHECK( is_verified( record ) );
  } );
}

BOOST_AUTO_TEST_CASE( already_connected_rejection_counts_no_failed_dial_test )
{
  check_expected_rejection_counts_no_failed_dial( *this, rejection_reason_code::already_connected, "p2p-protocol-already-connected" );
}

/// A connected_to_self rejection of the node's dial from a peer whose hello is not the node's own is a failed dial: a
/// record verified with GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS - 1 failed dials since counts as unverified after
/// it.  A dial reaching the node itself erases the record instead (dial_reaching_self_erases_its_record_test)
BOOST_AUTO_TEST_CASE( connected_to_self_rejection_from_another_node_counts_a_failed_dial_test )
{
  const uint32_t limit = GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS;
  const fc::ip::endpoint endpoint = unused_loopback_endpoint();
  set_data_dir( data_dir_with_verified_records( "p2p-protocol-connected-to-self", { endpoint }, limit - 1 ) );
  start_node();
  run( [&]()
  {
    auto rejecting = make_peer( "peer rejecting the node's hello as connected to itself" );
    reject_hello_of_node( *rejecting, rejection_reason_code::connected_to_self );
    rejecting->listen( endpoint.port() );
    p2p().add_node( endpoint );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return rejecting->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( rejecting->wait_closed( reply_timeout ) );
    BOOST_CHECK_MESSAGE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
      return record && record->number_of_failed_dials_since_verified >= limit;
    }, reply_timeout ), "the rejection was not counted as a failed dial" );
    const fc::optional< potential_peer_record > record = record_of( p2p(), endpoint );
    BOOST_REQUIRE( record );
    BOOST_CHECK( !is_verified( *record ) );
  } );
}

/// A8: a second connection from a node id that is already connected, with that node's key, is rejected as
/// already_connected, and the first connection survives. Of two connections between the same ids, the node with the
/// lower id keeps the choice: the peer's id here orders after the node's, so the node rejects (#932).
BOOST_AUTO_TEST_CASE( already_connected_test )
{
  start_node();
  run( [&]()
  {
    node_id_t node_id;
    {
      auto probe = make_peer( "probe" );
      connect_active( *probe );
      node_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    // the node's id is random bytes, not a key; ids compare bytewise, so the next number orders after it
    node_id_t duplicate_id = node_id;
    for( size_t i = sizeof( duplicate_id.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( duplicate_id.data[ i ] ) == 0; )
      ;
    BOOST_REQUIRE( node_id < duplicate_id );

    auto first = make_peer( "first connection" );
    first->hello().node_id = duplicate_id;
    connect_active( *first );
    auto second = make_peer( "second connection" );
    second->hello().node_id = duplicate_id;
    second->hello().key = first->key();
    second->connect( node_endpoint() );
    require_rejected( *second, rejection_reason_code::already_connected );

    require_kept( *first );
    BOOST_CHECK( node_lists( *first ) );
    BOOST_CHECK_EQUAL( number_of_connections(), 1u );
  } );
}

/// A8a: connections are told apart by key, not by the node id their hellos carry. A peer with the key of a connected
/// peer and another node id, as that node sends after it restarts, is rejected as already_connected while the first
/// connection stays (its id orders after the node's, so the node is the one that rejects, see A8). Peers with keys of
/// their own and the node id of a connected peer are accepted, whether that id orders before or after the node's, and
/// all of them stay
BOOST_AUTO_TEST_CASE( connected_node_id_with_another_key_test )
{
  start_node();
  run( [&]()
  {
    node_id_t node_id;
    {
      auto probe = make_peer( "probe" );
      connect_active( *probe );
      node_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    // ids compare bytewise: the next and the previous numbers order after and before the node's id
    node_id_t higher = node_id;
    for( size_t i = sizeof( higher.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( higher.data[ i ] ) == 0; )
      ;
    node_id_t even_higher = higher;
    for( size_t i = sizeof( even_higher.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( even_higher.data[ i ] ) == 0; )
      ;
    node_id_t lower = node_id;
    for( size_t i = sizeof( lower.data ); i-- > 0 && reinterpret_cast< unsigned char& >( lower.data[ i ] )-- == 0; )
      ;
    BOOST_REQUIRE( lower < node_id && node_id < higher && higher < even_higher );

    std::vector< std::unique_ptr< test_peer > > kept;
    for( const node_id_t& id : { lower, higher } )
      BOOST_TEST_CONTEXT( ( id < node_id ? "lower" : "higher" ) << " id than the node's" )
      {
        auto first = make_peer( "peer that names the id first" );
        first->hello().node_id = id;
        connect_active( *first );

        auto second = make_peer( "node whose id it is, connecting later" );
        second->hello().node_id = id;
        connect_active( *second );

        auto later = make_peer( "another node naming the id with a key of its own" );
        later->hello().node_id = id;
        connect_active( *later );

        require_kept( *first );
        require_kept( *second );
        require_kept( *later );
        BOOST_CHECK( node_lists( *first ) );
        BOOST_CHECK( node_lists( *second ) );
        BOOST_CHECK( node_lists( *later ) );
        kept.push_back( std::move( first ) );
        kept.push_back( std::move( second ) );
        kept.push_back( std::move( later ) );
      }

    auto connected = make_peer( "connected peer" );
    connected->hello().node_id = higher;
    connect_active( *connected );
    auto restarted = make_peer( "connected peer after a restart" );
    restarted->hello().key = connected->key();
    restarted->hello().node_id = even_higher;
    restarted->connect( node_endpoint() );
    require_rejected( *restarted, rejection_reason_code::already_connected );
    require_kept( *connected );
    BOOST_CHECK( node_lists( *connected ) );
  } );
}

/// A8b: a hello from a node id outside a non-empty allowed_peers list is rejected as blocked and closed, and the
/// addresses its peer offers in reply to the node's address request are not stored
BOOST_AUTO_TEST_CASE( blocked_node_id_test )
{
  start_node();
  run( [&]()
  {
    auto allowed = make_peer( "allowed peer" );
    p2p().set_allowed_peers( { allowed->node_id() } );
    connect_active( *allowed );

    auto offered = make_peer( "peer whose address the blocked peer offers" );
    const address_message offer = address_offer( offered->listen() );
    auto blocked = make_peer( "blocked peer" );
    blocked->on( address_request_message_type, [offer]( test_peer& self, const message& ) { self.send( offer ); } );
    blocked->connect( node_endpoint() );
    require_rejected( *blocked, rejection_reason_code::blocked );
    require_closed_with( *blocked, "allowed_peers" );
    fc::usleep( quiet_period );
    BOOST_CHECK( !offered->connected() );
    require_kept( *allowed );
  } );
}

/// A9, C1 (pruned): a node that keeps no block log (block-log-split 0) has pruned every block below its last
/// irreversible block, its tail. A hello from a peer more than GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS below the tail
/// is rejected ("I can't help you sync"), one within the grace is accepted (#967). An accepted peer that then asks
/// for block ids after a block that far below the tail, or from the start of the chain, is disconnected for it.
BOOST_AUTO_TEST_CASE( pruned_node_test )
{
  start_node( "", false, { config_line_t( { "block-log-split", { "0" } } ) } );
  run( [&]()
  {
    schedule_blocks( 60 );
    const uint32_t tail = last_irreversible_block_num();
    BOOST_REQUIRE_GT( tail, GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS + 1 );
    const std::string reason = "I can't help you sync";

    auto too_far = make_peer( "peer below the tail" );
    too_far->hello().last_known_block_number = tail - GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS - 1;
    too_far->connect( node_endpoint() );
    require_rejected( *too_far, rejection_reason_code::unspecified );
    BOOST_CHECK( too_far->rejection()->reason_string.find( reason ) != std::string::npos );

    auto within = make_peer( "peer within the grace" );
    within->hello().last_known_block_number = tail - GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS;
    connect_active( *within );
    // the hello doesn't have to name a block at all
    auto unknown = make_peer( "peer not saying where it is" );
    connect_active( *unknown );
    require_kept( *within );
    require_kept( *unknown );

    within->send( fetch_blockchain_item_ids_message( block_message_type,
      { fake_block_id( tail - GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS - 1, "old block" ) } ) );
    require_closed_with( *within, reason );
    unknown->send( fetch_blockchain_item_ids_message( block_message_type, {} ) );
    require_closed_with( *unknown, reason );
  } );
}

/// A10: a second hello on an accepted connection ends it
BOOST_AUTO_TEST_CASE( second_hello_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "repeating peer" );
    connect_active( *peer );
    peer->send_hello();
    require_closed_with( *peer, "unexpected hello" );
    BOOST_CHECK( wait_until( [&]() { return !node_lists( *peer ); }, reply_timeout ) );

    // the second hello is not decoded: one that wouldn't decode ends the connection the same way, in either form,
    // except a legacy hello after the peer's new one, which is ignored as it is in the handshake (A3)
    for( uint32_t type : { hello_message_type, legacy_hello_message_type } )
    {
      auto garbling = make_peer( "repeating legacy peer" );
      garbling->hello().hello_form = hello_options::form::legacy;
      connect_active( *garbling );
      garbling->send_raw( type, garbage( 40 ) );
      require_closed_with( *garbling, "unexpected hello" );
    }
    auto both = make_peer( "peer sending both hellos" );
    both->hello().hello_form = hello_options::form::both;
    connect_active( *both );
    both->send_raw( legacy_hello_message_type, garbage( 40 ) );
    require_kept( *both );
    BOOST_CHECK( node_lists( *both ) );
  } );
}

/// A10a: a hello is checked before it is decoded. One over GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE, one with more
/// than GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES user_data entries or a user_data value that isn't a scalar,
/// and one whose user_agent declares more bytes than follow are rejected as invalid, in both forms, though the
/// first three are signed correctly and would decode. A hello carrying the user_data released nodes send is accepted.
BOOST_AUTO_TEST_CASE( hello_checked_before_decoding_test )
{
  start_node();
  run( [&]()
  {
    for( hello_options::form form : { hello_options::form::current, hello_options::form::legacy } )
      BOOST_TEST_CONTEXT( "legacy " << ( form == hello_options::form::legacy ) )
      {
        auto oversized = make_peer( "oversized hello" );
        oversized->hello().hello_form = form;
        oversized->hello().user_agent = std::string( GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE, 'a' );

        auto crowded = make_peer( "crowded hello" );
        crowded->hello().hello_form = form;
        for( size_t i = 0; i < GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES; ++i )
          crowded->hello().extra_user_data[ "k" + std::to_string( i ) ] = true;

        auto nested = make_peer( "nested hello" );
        nested->hello().hello_form = form;
        nested->hello().extra_user_data[ "nested" ] = fc::mutable_variant_object( "a", 1 );

        auto long_agent = make_peer( "long user_agent hello" );
        long_agent->hello().count = 0;
        long_agent->ignore( hello_message_type );
        long_agent->ignore( legacy_hello_message_type );

        for( test_peer* peer : { oversized.get(), crowded.get(), nested.get(), long_agent.get() } )
          peer->connect( node_endpoint() );
        std::vector< char > payload = fc::raw::pack_to_vector( fc::unsigned_int( 15 * 1024 * 1024 ) );
        payload.resize( 200, 'a' );
        long_agent->send_raw( form == hello_options::form::legacy ? legacy_hello_message_type : hello_message_type, payload );

        for( test_peer* peer : { oversized.get(), crowded.get(), nested.get(), long_agent.get() } )
          BOOST_TEST_CONTEXT( peer->hello().user_agent.substr( 0, 32 ) )
            require_rejected( *peer, rejection_reason_code::invalid_hello_message );

        auto released = make_peer( "released node" );
        released->hello().hello_form = form;
        fc::mutable_variant_object& user_data = released->hello().extra_user_data;
        user_data[ "fc_git_revision_sha" ] = "0123456789abcdef0123456789abcdef01234567";
        user_data[ "fc_git_revision_unix_timestamp" ] = uint32_t( 1763000000 );
        user_data[ "platform" ] = "linux";
        user_data[ "bitness" ] = uint32_t( 64 );
        user_data[ "last_known_block_hash" ] = head_block_id();
        user_data[ "last_known_block_time" ] = fc::time_point_sec( 1763000000 );
        user_data[ "last_known_fork_block_number" ] = uint32_t( 0 );
        user_data[ "last_available_zstd_compression_dictionary_number" ] = *hive::chain::get_last_available_zstd_compression_dictionary_number();
        connect_active( *released );
        require_kept( *released );
      }
  } );
}

/// A10: a connection_accepted that answers no hello of the node's has no effect: a second one on an accepted connection
/// doesn't restart the address exchange, and one after the peer rejected the node's hello doesn't undo the rejection,
/// so the node still closes the connection once addresses are exchanged
BOOST_AUTO_TEST_CASE( unexpected_connection_accepted_test )
{
  start_node();
  run( [&]()
  {
    auto repeating = make_peer( "peer accepting twice" );
    connect_active( *repeating );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *repeating ); }, reply_timeout ) );
    const size_t address_requests = repeating->count( address_request_message_type );
    BOOST_REQUIRE_EQUAL( address_requests, 1u );
    repeating->send( connection_accepted_message() );
    require_kept( *repeating );
    BOOST_CHECK_EQUAL( repeating->count( address_request_message_type ), address_requests );
    BOOST_CHECK( node_lists( *repeating ) );

    auto turning = make_peer( "peer accepting after rejecting" );
    turning->on( hello_message_type, []( test_peer& self, const message& )
    {
      self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                              rejection_reason_code::unspecified, "rejected by the test" ) );
      self.send( connection_accepted_message() );
    } );
    turning->connect( node_endpoint() );
    require_closed_with( *turning, "You rejected my connection request" );
    BOOST_CHECK_EQUAL( turning->count( fetch_blockchain_item_ids_message_type ), 0u );
  } );
}

/// A11: a peer that rejects the node's hello, for each reason code, on inbound and outbound connections:
/// the node asks for addresses and then closes the connection, except after connected_to_self, which it
/// closes at once
BOOST_AUTO_TEST_CASE( peer_rejects_node_test )
{
  start_node();
  run( [&]()
  {
    const std::vector< rejection_reason_code > codes = {
      rejection_reason_code::unspecified, rejection_reason_code::different_chain, rejection_reason_code::already_connected,
      rejection_reason_code::connected_to_self, rejection_reason_code::not_accepting_connections, rejection_reason_code::blocked,
      rejection_reason_code::invalid_hello_message, rejection_reason_code::client_too_old,
      rejection_reason_code::too_many_connections_from_host };
    const auto rejecting_peer = [&]( rejection_reason_code code, const std::string& name )
    {
      auto peer = make_peer( name );
      peer->on( hello_message_type, [code]( test_peer& self, const message& )
      {
        self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(), code, "rejected by the test" ) );
      } );
      return peer;
    };
    const auto check = [&]( const test_peer& peer, rejection_reason_code code )
    {
      BOOST_TEST_CONTEXT( "reason code " << static_cast< int >( code ) )
      {
        if( code == rejection_reason_code::connected_to_self )
          BOOST_CHECK( peer.wait_closed( reply_timeout ) );
        else
          require_closed_with( peer, "You rejected my connection request" );
      }
    };

    std::vector< std::unique_ptr< test_peer > > inbound;
    for( rejection_reason_code code : codes )
    {
      inbound.push_back( rejecting_peer( code, "inbound rejecting peer" ) );
      inbound.back()->connect( node_endpoint() );
    }
    for( size_t i = 0; i < codes.size(); ++i )
      check( *inbound[ i ], codes[ i ] );

    std::vector< std::unique_ptr< test_peer > > outbound;
    for( rejection_reason_code code : { rejection_reason_code::not_accepting_connections, rejection_reason_code::already_connected } )
    {
      outbound.push_back( rejecting_peer( code, "outbound rejecting peer" ) );
      p2p().add_node( outbound.back()->listen() );
    }
    BOOST_REQUIRE( wait_until( [&]() { return std::all_of( outbound.begin(), outbound.end(), []( const auto& p ) { return p->connected(); } ); },
                               fc::seconds( 30 ) ) );
    check( *outbound[ 0 ], rejection_reason_code::not_accepting_connections );
    check( *outbound[ 1 ], rejection_reason_code::already_connected );
  } );
}

/// The reason a peer gives for rejecting the node's hello is cut before the node records it: the record of a peer
/// rejecting with a reason as long as a message before a hello may hold keeps its beginning, within the bounds of a
/// record
BOOST_AUTO_TEST_CASE( long_rejection_reason_recorded_cut_test )
{
  start_node();
  run( [&]()
  {
    const std::string reason = "full " + std::string( GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE - 1024, 'r' );
    auto peer = make_peer( "peer rejecting with a long reason" );
    peer->on( hello_message_type, [reason]( test_peer& self, const message& )
    {
      self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                              rejection_reason_code::not_accepting_connections, reason ) );
    } );
    const fc::ip::endpoint listening = peer->listen();
    p2p().add_node( listening );
    BOOST_REQUIRE( wait_until( [&]() { return peer->connected(); }, fc::seconds( 30 ) ) );
    require_closed_with( *peer, "You rejected my connection request" );

    fc::optional< potential_peer_record > record;
    BOOST_REQUIRE_MESSAGE( wait_until( [&]()
    {
      for( const potential_peer_record& known : p2p().get_potential_peers() )
        if( known.endpoint == listening && known.last_error &&
            known.last_error->to_string().find( "Peer rejected our connection" ) != std::string::npos )
          record = known;
      return record.valid();
    }, reply_timeout ), "the node did not record the rejection" );
    const std::string recorded = record->last_error->to_string();
    BOOST_CHECK_NE( recorded.find( "reason: full rrr" ), std::string::npos );
    BOOST_CHECK_LE( recorded.size(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH + GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH + 1 );
    BOOST_CHECK_LE( fc::json::to_string( *record ).size(), GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE / GRAPHENE_NET_MAX_PEERDB_SIZE );
  } );
}

/// A12 (T): a connection that stalls in the handshake is closed once peer_inactivity_timeout (2 s here) passes,
/// not before: after the TCP connect with no key exchange, after the key exchange with no hello, and after
/// the hello with no reply to the node's hello
BOOST_AUTO_TEST_CASE( handshake_inactivity_test )
{
  const uint32_t timeout = 2;
  start_node( R"("peer_inactivity_timeout":)" + std::to_string( timeout ) );
  run( [&]()
  {
    raw_connection no_key_exchange( peer_thread );
    const fc::time_point tcp_connected = fc::time_point::now();
    no_key_exchange.connect_plain( node_endpoint() );

    auto no_hello = make_peer( "silent after key exchange" );
    no_hello->hello().count = 0;
    no_hello->ignore( hello_message_type );
    no_hello->ignore( legacy_hello_message_type );
    no_hello->connect( node_endpoint() );

    auto no_reply = make_peer( "silent after hello" );
    no_reply->ignore( hello_message_type );
    no_reply->ignore( legacy_hello_message_type );
    no_reply->connect( node_endpoint() );

    // the node checks once a second; the slack is for a loaded host
    const fc::microseconds latest = fc::seconds( timeout + 1 + 10 );
    BOOST_REQUIRE( no_key_exchange.wait_closed( latest ) );
    BOOST_REQUIRE( no_hello->wait_closed( latest ) );
    BOOST_REQUIRE( no_reply->wait_closed( latest ) );
    // the node's timestamps are in whole seconds
    const fc::microseconds earliest = fc::seconds( timeout ) - fc::seconds( 1 );
    BOOST_CHECK_GE( ( no_key_exchange.closed_at() - tcp_connected ).count(), earliest.count() );
    BOOST_CHECK_GE( ( no_hello->closed_at() - no_hello->connected_at() ).count(), earliest.count() );
    BOOST_CHECK_GE( ( no_reply->closed_at() - no_reply->connected_at() ).count(), earliest.count() );
    BOOST_CHECK_EQUAL( no_reply->count( connection_accepted_message_type ), 1u );
  } );
}

/// A12a (T): with a long peer_inactivity_timeout, an inbound connection that sends no key is closed
/// GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC after it was accepted (the node checks once a second), not before, while one
/// that did the key exchange and sends nothing more stays open
BOOST_AUTO_TEST_CASE( no_key_exchange_closed_promptly_test )
{
  start_node( R"("peer_inactivity_timeout":60)" );
  run( [&]()
  {
    raw_connection keyed( peer_thread );
    keyed.connect_secure( node_endpoint() );

    raw_connection no_key( peer_thread );
    const fc::time_point tcp_connected = fc::time_point::now();
    no_key.connect_plain( node_endpoint() );

    // the slack is for a loaded host, and ends well before GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC
    BOOST_REQUIRE( no_key.wait_closed( fc::seconds( GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC + 1 + 5 ) ) );
    BOOST_CHECK_GE( ( no_key.closed_at() - tcp_connected ).count(), fc::seconds( GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC ).count() );
    BOOST_CHECK( !keyed.closed() );
  } );
}

/// A13: a peer that skips its hello, here one from another chain (the hello is where the node would learn
/// that), gets answers only to the requests allowed before a hello: time and addresses. Its requests for
/// block ids and blocks go unanswered, and neither they nor addresses make it an active connection that the
/// node syncs with or advertises blocks to. A peer that sends its hello first and its request right after,
/// without waiting for connection_accepted, is answered.
BOOST_AUTO_TEST_CASE( messages_before_hello_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto listening = make_peer( "listening peer" );
    connect_in_sync( *listening );

    auto skipping = make_peer( "other chain peer skipping its hello" );
    skipping->hello().chain_id = chain_id_type( fc::sha256::hash( std::string( "another chain" ) ) );
    skipping->hello().count = 0;
    skipping->ignore( hello_message_type );
    skipping->ignore( legacy_hello_message_type );
    skipping->connect( node_endpoint() );

    const current_time_reply_message time = request< current_time_reply_message >( *skipping, current_time_request_message( fc::time_point::now() ) );
    BOOST_CHECK( time.request_received_time != fc::time_point() );

    // the node learns from the hello that a peer understands the IPv6-aware messages, so without one it
    // answers in the legacy form
    request< legacy_address_message >( *skipping, address_request_message() );
    BOOST_CHECK_EQUAL( skipping->count( address_message_type ), 0u );

    skipping->send( fetch_blockchain_item_ids_message( block_message_type, {} ) );
    skipping->send( fetch_items_message( block_message_type, { block_id( 1 ) } ) );
    skipping->send( address_message() );

    // a block the node advertises to its active peers while the skipping peer waits
    const uint32_t next = get_block_num() + 1;
    wait_for_block_num( next );
    const block_id_type id = block_id( next );
    BOOST_REQUIRE( wait_until( [&]()
    {
      for( const item_ids_inventory_message& inventory : listening->received_as< item_ids_inventory_message >() )
        if( std::find( inventory.item_hashes_available.begin(), inventory.item_hashes_available.end(), id ) != inventory.item_hashes_available.end() )
          return true;
      return false;
    }, reply_timeout ) );
    fc::usleep( quiet_period );

    BOOST_CHECK_EQUAL( skipping->count( blockchain_item_ids_inventory_message_type ), 0u );
    BOOST_CHECK_EQUAL( skipping->count( block_message_type ), 0u );
    BOOST_CHECK_EQUAL( skipping->count( compressed_block_message_type ), 0u );
    BOOST_CHECK_EQUAL( skipping->count( item_not_available_message_type ), 0u );
    BOOST_CHECK_EQUAL( skipping->count( item_ids_inventory_message_type ), 0u );
    // the node asks a peer for block ids once it takes it up
    BOOST_CHECK_EQUAL( skipping->count( fetch_blockchain_item_ids_message_type ), 0u );
    BOOST_CHECK_EQUAL( skipping->count( connection_accepted_message_type ), 0u );
    BOOST_CHECK( !node_lists( *skipping ) );
    BOOST_CHECK( node_lists( *listening ) );

    auto eager = make_peer( "eager legacy peer" );
    eager->hello().hello_form = hello_options::form::legacy;
    eager->connect( node_endpoint() );
    const blockchain_item_ids_inventory_message ids =
      request< blockchain_item_ids_inventory_message >( *eager, fetch_blockchain_item_ids_message( block_message_type, {} ) );
    BOOST_CHECK( !ids.item_hashes_available.empty() );
    BOOST_CHECK( eager->accepted() );
    BOOST_CHECK( wait_until( [&]() { return node_lists( *eager ); }, reply_timeout ) );
    require_kept( *eager );
  } );
}

/// A14 (T): 200 connections from one host (loopback, here neither exempt nor limited per host) that do the key
/// exchange and never send a hello, though they send a time request every second, which the node answers: the node
/// holds GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS of them at once, each one past those closing the oldest
/// held, so the last ones stay. They hold no connection slot, so meanwhile the node, short of its desired 2
/// connections, dials a peer another peer tells it about. The time requests don't keep them open: each is closed
/// GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC after it started, not before. Then a peer connecting is taken up.
BOOST_AUTO_TEST_CASE( pre_hello_flood_test )
{
  start_node( R"("desired_number_of_connections":2,"host_limit_exempt_subnets":[],"maximum_connections_per_host":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );

    const fc::time_point flood_started = fc::time_point::now();
    std::vector< std::unique_ptr< raw_connection > > held = connect_without_hello( peer_thread, node_endpoint(), 200 );
    const fc::time_point flood_done = fc::time_point::now();
    BOOST_REQUIRE_EQUAL( held.size(), 200u );
    const auto open_count = [&]() { return size_t( std::count_if( held.begin(), held.end(), []( const auto& c ) { return !c->closed(); } ) ); };
    const size_t limit = GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS;
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return open_count() <= limit; }, reply_timeout ), open_count() << " are open" );
    for( size_t i = 0; i < held.size(); ++i )
      BOOST_CHECK_MESSAGE( held[ i ]->closed() == ( i < held.size() - limit ), "connection " << i );
    held.erase( held.begin(), held.end() - limit );
    BOOST_REQUIRE_EQUAL( open_count(), held.size() );

    // add_node() would dial however many connections the node has; a learned address is dialed only while it wants more
    auto dialed = make_peer( "peer the node dials during the flood" );
    const fc::ip::endpoint dialed_endpoint = dialed->listen();
    const fc::time_point dial_deadline = fc::time_point::now() + reply_timeout;
    while( !dialed->connected() && fc::time_point::now() < dial_deadline )
    {
      address_message relayed;
      relayed.addresses.emplace_back( dialed_endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                      peer_connection_direction::inbound, firewalled_state::not_firewalled );
      relay->send( relayed );
      fc::usleep( fc::milliseconds( 250 ) );
    }
    BOOST_CHECK_MESSAGE( dialed->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer it dialed" );
    BOOST_CHECK( node_lists( *dialed ) );
    BOOST_REQUIRE_MESSAGE( fc::time_point::now() < flood_started + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC - 2 ),
                           "the dial took too long to tell whether the flood was still held" );
    BOOST_CHECK_EQUAL( open_count(), held.size() );

    // the node checks once a second; the slack is for a loaded host
    const fc::time_point latest = flood_done + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC + 1 + 10 );
    while( open_count() > 0 && fc::time_point::now() < latest )
    {
      for( const auto& connection : held )
        if( !connection->closed() )
        {
          try
          {
            connection->write( time_request_frame() );
          }
          catch( const fc::exception& )
          {
            // the node closed it since closed() was read
          }
        }
      fc::usleep( fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_EQUAL( open_count(), 0u );
    // all of them started after the flood did; the slack is for the node checking once a second
    const fc::time_point earliest = flood_started + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC ) - fc::seconds( 1 );
    for( const auto& connection : held )
      BOOST_CHECK_GE( connection->closed_at().time_since_epoch().count(), earliest.time_since_epoch().count() );

    auto after = make_peer( "peer after the flood" );
    connect_active( *after );
    require_kept( *dialed );
    require_kept( *relay );
  } );
}

/// A15: with loopback not exempt from the per-host limit, connections from 127.0.0.1 that do the key exchange and
/// send no hello are taken on only GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST at a time: the rest, and a
/// peer on that host that would send its hello, are closed at accept. A peer on another host (127.0.0.2) is taken up.
BOOST_AUTO_TEST_CASE( pre_hello_connections_per_host_test )
{
  start_node( R"("host_limit_exempt_subnets":[],"peer_inactivity_timeout":60)" );
  run( [&]()
  {
    std::vector< std::unique_ptr< raw_connection > > held = connect_without_hello( peer_thread, node_endpoint(), 20 );
    BOOST_CHECK_EQUAL( held.size(), size_t( GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST ) );

    auto same_host = make_peer( "peer on the flooding host" );
    BOOST_CHECK_THROW( same_host->connect( node_endpoint() ), fc::exception );

    auto other_host = make_peer( "peer on another host" );
    other_host->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE_MESSAGE( other_host->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    BOOST_CHECK( node_lists( *other_host ) );
    for( const auto& connection : held )
      BOOST_CHECK( !connection->closed() );
  } );
}

/// A15a: with every place for inbound connections that have sent no hello held, two each from 16 hosts (loopback not
/// exempt, all in one network group), a peer on a 17th host is taken up and completes its handshake: the oldest held
/// connection is closed for it, the others stay open. The places are held well within GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC.
BOOST_AUTO_TEST_CASE( pre_hello_connections_give_way_test )
{
  start_node( R"("host_limit_exempt_subnets":[],"peer_inactivity_timeout":60)" );
  run( [&]()
  {
    const fc::time_point started = fc::time_point::now();
    std::vector< std::unique_ptr< raw_connection > > held = fill_pre_hello_places( peer_thread, node_endpoint() );

    auto newcomer = make_peer( "peer on a 17th host" );
    newcomer->connect( node_endpoint(), loopback_host( held.size() / GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST + 1 ) );
    BOOST_REQUIRE_MESSAGE( newcomer->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    BOOST_CHECK( node_lists( *newcomer ) );
    BOOST_CHECK( held.front()->wait_closed( reply_timeout ) );
    for( size_t i = 1; i < held.size(); ++i )
      BOOST_CHECK_MESSAGE( !held[ i ]->closed(), "connection " << i );
    BOOST_REQUIRE_MESSAGE( fc::time_point::now() < started + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC - 2 ),
                           "the case took too long to tell whether the places were still held" );
  } );
}

/// An address exempt from the per-host limit counts toward the node-wide bound on inbound connections that have
/// sent no hello: with every place held by other hosts, a peer at an exempt address is taken up and the oldest held
/// connection is closed for it, the others stay open
BOOST_AUTO_TEST_CASE( exempt_address_within_pre_hello_limit_test )
{
  start_node( R"("host_limit_exempt_subnets":["127.0.0.100"],"peer_inactivity_timeout":60)" );
  run( [&]()
  {
    const fc::time_point started = fc::time_point::now();
    std::vector< std::unique_ptr< raw_connection > > held = fill_pre_hello_places( peer_thread, node_endpoint() );

    auto exempt = make_peer( "peer at an exempt address" );
    exempt->connect( node_endpoint(), "127.0.0.100" );
    BOOST_REQUIRE_MESSAGE( exempt->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    BOOST_CHECK( node_lists( *exempt ) );
    BOOST_CHECK( held.front()->wait_closed( reply_timeout ) );
    for( size_t i = 1; i < held.size(); ++i )
      BOOST_CHECK_MESSAGE( !held[ i ]->closed(), "connection " << i );
    BOOST_REQUIRE_MESSAGE( fc::time_point::now() < started + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC - 2 ),
                           "the case took too long to tell whether the places were still held" );
  } );
}

/// An address exempt from the per-host limit (127.0.0.1, a proxy's address) is held to the node-wide bound on
/// inbound connections whose hello the node hasn't accepted, though not to the per-host ones: with a hard per-host
/// limit of 2, three peers from it are active, filling the node's maximum of 3. Then
/// GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS more from it are all taken on (past the per-host bound of
/// those) and send a hello, which the node rejects as it is full; they keep the connection open and don't ask for
/// addresses, so the node holds them. A further connection from the exempt address is closed at accept, as every
/// one held sent its hello, and none of those held is closed for it.
BOOST_AUTO_TEST_CASE( exempt_address_refused_past_pre_hello_limit_test )
{
  start_node( R"("desired_number_of_connections":3,"maximum_number_of_connections":3,"maximum_connections_per_host":2,)"
              R"("relax_per_host_limit":false,"host_limit_exempt_subnets":["127.0.0.1"],"peer_inactivity_timeout":60)" );
  run( [&]()
  {
    std::vector< std::unique_ptr< test_peer > > active;
    for( size_t i = 0; i < 3; ++i )
    {
      active.push_back( make_peer( "active peer " + std::to_string( i ) + " via the proxy" ) );
      connect_active( *active.back() );
    }

    const fc::time_point started = fc::time_point::now();
    std::vector< std::unique_ptr< test_peer > > rejected;
    for( size_t i = 0; i < GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS; ++i )
    {
      rejected.push_back( make_peer( "rejected peer " + std::to_string( i ) + " via the proxy" ) );
      test_peer& peer = *rejected.back();
      peer.on( connection_rejected_message_type, []( test_peer&, const message& ) {} );
      peer.on( address_request_message_type, []( test_peer&, const message& ) {} );
      peer.connect( node_endpoint() );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return bool( peer.rejection() ); }, reply_timeout ),
                             "the node did not reject the hello of peer " << i );
    }

    raw_connection further( peer_thread );
    BOOST_CHECK_THROW( further.connect_secure( node_endpoint() ), fc::exception );
    fc::usleep( fc::milliseconds( 500 ) );
    for( size_t i = 0; i < rejected.size(); ++i )
      BOOST_CHECK_MESSAGE( !rejected[ i ]->closed(), "rejected peer " << i );
    for( const auto& peer : active )
      require_kept( *peer );
    BOOST_REQUIRE_MESSAGE( fc::time_point::now() < started + fc::seconds( GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC - 2 ),
                           "the case took too long to tell whether the rejected peers were still held" );
  } );
}

/// A16: until the node accepts a peer's hello, a message header announcing more than
/// GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE ends the connection as soon as it is read, while one announcing less
/// waits for its bytes; once the hello is accepted, a larger message (of a type the node ignores) is read whole
BOOST_AUTO_TEST_CASE( pre_hello_message_size_test )
{
  start_node();
  run( [&]()
  {
    raw_connection oversized( peer_thread );
    oversized.connect_secure( node_endpoint() );
    oversized.write( raw_connection::frame( GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE + 1, current_time_request_message_type ) );

    raw_connection within_limit( peer_thread );
    within_limit.connect_secure( node_endpoint() );
    within_limit.write( raw_connection::frame( GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE, current_time_request_message_type ) );

    BOOST_CHECK( oversized.wait_closed( reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_CHECK( !within_limit.closed() );

    auto active = make_peer( "active peer" );
    connect_active( *active );
    active->send_raw( 1234, garbage( 2 * GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE ) );
    require_kept( *active );
    request< current_time_reply_message >( *active, current_time_request_message( fc::time_point::now() ) );
  } );
}

/// A17: addresses from a connection that has sent the node no hello are not stored, so the node doesn't dial
/// them: neither those sent unsolicited by a peer skipping its hello, nor those a peer skipping its hello sends in
/// reply to the address request the node makes once that peer accepted the node's hello. The same address from an
/// active peer is dialed, which the node, short of its desired connections, does at once.
BOOST_AUTO_TEST_CASE( addresses_before_hello_test )
{
  start_node();
  run( [&]()
  {
    auto offered = make_peer( "peer whose address is offered" );
    const fc::ip::endpoint offered_endpoint = offered->listen();
    address_message offer;
    offer.addresses.emplace_back( offered_endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                  peer_connection_direction::inbound, firewalled_state::not_firewalled );

    auto unsolicited = make_peer( "peer skipping its hello, offering addresses unasked" );
    unsolicited->hello().count = 0;
    unsolicited->ignore( hello_message_type );
    unsolicited->ignore( legacy_hello_message_type );
    unsolicited->connect( node_endpoint() );
    unsolicited->send( offer );

    auto answering = make_peer( "peer skipping its hello, answering the node's address request" );
    answering->hello().count = 0;
    answering->on( address_request_message_type, [offer]( test_peer& self, const message& ) { self.send( offer ); } );
    answering->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( answering->wait_for( address_request_message_type, reply_timeout ), "the node did not ask for addresses" );

    fc::usleep( quiet_period );
    BOOST_CHECK( !offered->connected() );
    BOOST_CHECK( !node_lists( *unsolicited ) );
    BOOST_CHECK( !node_lists( *answering ) );

    auto relay = make_peer( "active peer offering the same address" );
    connect_active( *relay );
    relay->send( offer );
    BOOST_CHECK_MESSAGE( offered->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not dial the address an active peer offered" );
    BOOST_CHECK( node_lists( *offered ) );
  } );
}

/// A18: addresses a peer whose valid hello the node rejected for a reason of its own, here a second connection of a
/// node it is connected to, sends in reply to the node's address request are stored and dialed: that exchange is what
/// such a rejection keeps the connection open for. Those such a peer sends unasked, here after the rejection while
/// it leaves the node's hello unanswered so the node asks for none, are not, and neither are those from a peer whose
/// hello it rejected as invalid, whether sent right behind the hello or in reply to the node's address request.
BOOST_AUTO_TEST_CASE( addresses_after_rejected_hello_test )
{
  start_node();
  run( [&]()
  {
    auto offered_by_forger = make_peer( "peer whose address a forging peer offers" );
    const address_message forged_offer = address_offer( offered_by_forger->listen() );
    auto forging = make_peer( "forging peer offering addresses" );
    forging->hello().signing_key = fc::ecc::private_key::generate();
    forging->on( address_request_message_type, [forged_offer]( test_peer& self, const message& ) { self.send( forged_offer ); } );
    forging->connect( node_endpoint() );
    forging->send( forged_offer );
    require_rejected( *forging, rejection_reason_code::invalid_hello_message );
    fc::usleep( quiet_period );
    BOOST_CHECK( !offered_by_forger->connected() );

    node_id_t duplicate_id;
    {
      auto probe = make_peer( "probe" );
      connect_active( *probe );
      duplicate_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    // ordering after the node's id, so the node is the one that rejects the second connection (see A8)
    const node_id_t node_id = duplicate_id;
    for( size_t i = sizeof( duplicate_id.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( duplicate_id.data[ i ] ) == 0; )
      ;
    BOOST_REQUIRE( node_id < duplicate_id );

    auto first = make_peer( "first connection" );
    first->hello().node_id = duplicate_id;
    connect_active( *first );

    auto offered_unasked = make_peer( "peer whose address a rejected peer offers unasked" );
    const address_message unasked_offer = address_offer( offered_unasked->listen() );
    auto unasked = make_peer( "second connection, offering addresses unasked" );
    unasked->hello().node_id = duplicate_id;
    unasked->hello().key = first->key();
    unasked->ignore( hello_message_type );
    unasked->on( connection_rejected_message_type, [unasked_offer]( test_peer& self, const message& ) { self.send( unasked_offer ); } );
    unasked->connect( node_endpoint() );
    require_rejected( *unasked, rejection_reason_code::already_connected );
    require_closed_with( *unasked, "I rejected your connection request" );
    BOOST_CHECK_EQUAL( unasked->count( address_request_message_type ), 0u );
    fc::usleep( quiet_period );
    BOOST_CHECK( !offered_unasked->connected() );

    auto offered = make_peer( "peer whose address a rejected peer offers" );
    const address_message offer = address_offer( offered->listen() );
    auto second = make_peer( "second connection, offering addresses" );
    second->hello().node_id = duplicate_id;
    second->hello().key = first->key();
    second->on( address_request_message_type, [offer]( test_peer& self, const message& ) { self.send( offer ); } );
    second->connect( node_endpoint() );
    require_rejected( *second, rejection_reason_code::already_connected );
    BOOST_CHECK_MESSAGE( offered->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                         "the node did not dial the address a peer it rejected offered" );
    BOOST_CHECK( node_lists( *offered ) );
    BOOST_CHECK( !offered_by_forger->connected() );
    BOOST_CHECK( !offered_unasked->connected() );
  } );
}

// ---------------------------------------------------------------------------------------------------------
// B. Framing and decoding
// ---------------------------------------------------------------------------------------------------------

/// B1: a message header claiming more than MAX_MESSAGE_SIZE ends that connection, and only that one
BOOST_AUTO_TEST_CASE( oversized_message_header_test )
{
  start_node();
  run( [&]()
  {
    auto bystander = make_peer( "bystander" );
    connect_active( *bystander );

    raw_connection raw( peer_thread );
    raw.connect_secure( node_endpoint() );
    raw.write( raw_connection::frame( MAX_MESSAGE_SIZE + 1, current_time_request_message_type ) );
    BOOST_REQUIRE( raw.wait_closed( reply_timeout ) );

    require_kept( *bystander );
    BOOST_CHECK( node_lists( *bystander ) );
  } );
}

/// B2: a payload that doesn't decode as its core message type ends the connection, without a closing
/// message (the exception ends the read loop), for every core message type the node decodes. Truncated
/// payloads don't decode for any type; 40 bytes of 0xff decode for the fixed-size types (whose extra
/// bytes are ignored) but not for those that start with a length, which then claims far more than follows.
/// The hellos are left out: on a connection that sent a hello they are refused or ignored undecoded (see A3, A10),
/// and so is get_current_connections_reply, which the node never asks for (C7).
BOOST_AUTO_TEST_CASE( undecodable_payload_test )
{
  start_node();
  run( [&]()
  {
    auto bystander = make_peer( "bystander" );
    connect_active( *bystander );

    const std::vector< uint32_t > fixed_size_types = {
      item_not_available_message_type, item_busy_message_type, current_time_request_message_type, current_time_reply_message_type,
      legacy_check_firewall_message_type, legacy_check_firewall_reply_message_type };
    const std::vector< uint32_t > length_prefixed_types = {
      item_ids_inventory_message_type, blockchain_item_ids_inventory_message_type, fetch_blockchain_item_ids_message_type,
      fetch_items_message_type, address_message_type, legacy_address_message_type, legacy_connection_rejected_message_type,
      connection_rejected_message_type, check_firewall_message_type, check_firewall_reply_message_type, trx_message_type };
    struct attempt
    {
      uint32_t type;
      std::vector< char > payload;
      bool closes;
      std::unique_ptr< test_peer > peer;
    };
    std::vector< attempt > attempts;
    for( uint32_t type : fixed_size_types )
    {
      attempts.push_back( { type, {}, true, nullptr } );
      attempts.push_back( { type, garbage( 3 ), true, nullptr } );
      attempts.push_back( { type, garbage( 40 ), false, nullptr } );
    }
    for( uint32_t type : length_prefixed_types )
    {
      attempts.push_back( { type, {}, true, nullptr } );
      attempts.push_back( { type, garbage( 3 ), true, nullptr } );
      attempts.push_back( { type, garbage( 40 ), true, nullptr } );
    }
    for( attempt& a : attempts )
    {
      a.peer = make_peer( "garbling peer" );
      connect_active( *a.peer );
      a.peer->send_raw( a.type, a.payload );
    }
    fc::usleep( quiet_period );
    for( const attempt& a : attempts )
      BOOST_TEST_CONTEXT( "message type " << a.type << ", " << a.payload.size() << " bytes" )
      {
        if( a.closes )
        {
          BOOST_CHECK_MESSAGE( a.peer->wait_closed( reply_timeout ), "the node kept the connection" );
          BOOST_CHECK( !a.peer->closing_message() );
        }
        else
          BOOST_CHECK_MESSAGE( !a.peer->closed(), "the node closed the connection" );
      }
    BOOST_CHECK( !bystander->closed() );
    BOOST_CHECK( node_lists( *bystander ) );
  } );
}

/// B3: a message type the node doesn't know is ignored, inside the core range and outside it
BOOST_AUTO_TEST_CASE( unknown_message_type_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "inventive peer" );
    connect_active( *peer );
    peer->send_raw( core_message_type_last - 1, garbage( 16 ) );
    peer->send_raw( core_message_type_last + 1, garbage( 16 ) );
    peer->send_raw( 1234, garbage( 16 ) );
    require_kept( *peer );
    // and the connection still works
    request< current_time_reply_message >( *peer, current_time_request_message( fc::time_point::now() ) );
  } );
}

/// B4: a connection dropped in the middle of a message, or without a closing message, is closed by the node
/// too, without affecting other peers
BOOST_AUTO_TEST_CASE( dropped_connection_test )
{
  start_node();
  run( [&]()
  {
    auto bystander = make_peer( "bystander" );
    connect_active( *bystander );

    auto quitter = make_peer( "quitter" );
    connect_active( *quitter );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *quitter ); }, reply_timeout ) );
    quitter->close();
    BOOST_CHECK( wait_until( [&]() { return !node_lists( *quitter ); }, reply_timeout ) );

    raw_connection truncated( peer_thread );
    truncated.connect_secure( node_endpoint() );
    // a header announcing 1000 bytes and only the first few of them
    truncated.write( raw_connection::frame( 1000, current_time_request_message_type, garbage( 8, 0 ) ) );
    truncated.close();

    require_kept( *bystander );
    BOOST_CHECK_EQUAL( number_of_connections(), 1u );
  } );
}

/// B5: a closing_connection_message, with or without closing_due_to_error and also one that doesn't decode,
/// is a close request: the node records it and leaves closing the socket to the peer (it closes it itself
/// only when it asked first), so the connection stays until the peer closes it, and then it is gone. An
/// undecodable one doesn't end the connection as a decoding error would (B2), nor does one whose exception (which
/// the node doesn't decode) is garbage filling the message, or one whose reason is longer than the node keeps.
BOOST_AUTO_TEST_CASE( closing_connection_message_test )
{
  start_node();
  run( [&]()
  {
    std::vector< std::unique_ptr< test_peer > > peers;
    for( int i = 0; i < 5; ++i )
    {
      peers.push_back( make_peer( "closing peer" ) );
      connect_active( *peers.back() );
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == peers.size(); }, reply_timeout ) );
    peers[ 0 ]->send( closing_connection_message( "bye" ) );
    peers[ 1 ]->send( closing_connection_message( "bye", true, fc::exception( FC_LOG_MESSAGE( warn, "the test is done with you" ) ) ) );
    peers[ 2 ]->send_raw( closing_connection_message_type, garbage( 40 ) );
    message garbled_exception( closing_connection_message( "bye", true ) );
    garbled_exception.data.pop_back(); // the absent exception
    garbled_exception.data.resize( GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE, '\xff' );
    garbled_exception.size = static_cast< uint32_t >( garbled_exception.data.size() );
    peers[ 3 ]->send( garbled_exception );
    peers[ 4 ]->send( closing_connection_message( std::string( GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE, 'r' ) ) );
    for( const auto& peer : peers )
      require_kept( *peer );
    for( const auto& peer : peers )
      peer->close();
    BOOST_CHECK( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
  } );
}

/// B5b (T): what a peer sends on a connection the node is closing has no effect: a block and a transaction it
/// didn't ask for, a second hello and a request for block ids get no reply and no second closing message. The node
/// closes the socket GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT (20 s) after its closing message, however the peer keeps
/// sending, and the connection leaves every list. A peer that answers with its own closing message is closed at once.
BOOST_AUTO_TEST_CASE( closing_connection_handles_nothing_test )
{
  const std::vector< block_ptr > chain = generate_chain( 3 );
  start_node();
  run( [&]()
  {
    auto lingering = make_peer( "peer that keeps sending on a closing connection" );
    lingering->keep_open_when_asked_to_close();
    connect_active( *lingering );
    lingering->send( block_message( chain[ 0 ] ) );
    BOOST_REQUIRE( lingering->wait_for( closing_connection_message_type, reply_timeout ) );
    const fc::time_point asked_to_close = lingering->received( closing_connection_message_type ).front().time;
    const size_t ids_replies = lingering->count( blockchain_item_ids_inventory_message_type );
    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                             "sent while closing", get_default_expiration() );
    const fc::time_point give_up = asked_to_close + fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT + 10 );
    while( !lingering->closed() && fc::time_point::now() < give_up )
    {
      lingering->send( block_message( chain[ 1 ] ) );
      lingering->send( trx_message( transaction ) );
      lingering->send_hello();
      lingering->send( fetch_blockchain_item_ids_message( block_message_type, {} ) );
      fc::usleep( fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( lingering->closed(), "the node did not close the connection" );
    BOOST_CHECK_LE( ( lingering->closed_at() - asked_to_close ).count(), fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT + 3 ).count() );
    BOOST_CHECK_EQUAL( lingering->count( closing_connection_message_type ), 1u );
    BOOST_CHECK_EQUAL( lingering->count( blockchain_item_ids_inventory_message_type ), ids_replies );
    BOOST_CHECK( wait_until( [&]() { return number_of_connections() == 0 && inactive_connections() == 0; }, reply_timeout ) );

    auto answering = make_peer( "peer that answers the closing message with its own" );
    answering->keep_open_when_asked_to_close();
    connect_active( *answering );
    answering->send( block_message( chain[ 0 ] ) );
    BOOST_REQUIRE( answering->wait_for( closing_connection_message_type, reply_timeout ) );
    answering->send( closing_connection_message( "bye" ) );
    BOOST_CHECK( answering->wait_closed( fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT / 4 ) ) );
    BOOST_CHECK( wait_until( [&]() { return number_of_connections() == 0 && inactive_connections() == 0; }, reply_timeout ) );
  } );
}

/// B5c: a connection whose hello the node refused is closed once the rejection and the closing message are written,
/// within GRAPHENE_NET_REFUSED_HELLO_CLOSE_SEC, also when the peer doesn't close it when asked
BOOST_AUTO_TEST_CASE( refused_hello_closed_promptly_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "refused peer that keeps its socket open" );
    peer->keep_open_when_asked_to_close();
    peer->hello().signing_key = fc::ecc::private_key::generate();
    peer->connect( node_endpoint() );
    BOOST_REQUIRE( peer->wait_for( closing_connection_message_type, reply_timeout ) );
    const fc::time_point asked_to_close = peer->received( closing_connection_message_type ).front().time;
    BOOST_REQUIRE_MESSAGE( peer->wait_closed( fc::seconds( GRAPHENE_NET_REFUSED_HELLO_CLOSE_SEC + 3 ) ), "the node did not close the connection" );
    BOOST_CHECK_LT( ( peer->closed_at() - asked_to_close ).count(), fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT / 2 ).count() );
    BOOST_REQUIRE( peer->rejection() );
    BOOST_CHECK_EQUAL( static_cast< int >( peer->rejection()->reason_code.value ), static_cast< int >( rejection_reason_code::invalid_hello_message ) );
    require_closed_with( *peer, "Invalid signature in hello message" );
    BOOST_CHECK( wait_until( [&]() { return inactive_connections() == 0; }, reply_timeout ) );
  } );
}

/// B5d: sync blocks the node asked of a peer whose connection it starts closing are asked of another peer at once, not
/// when that connection is gone (up to GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT later); so is a block it asked for in live
/// mode, closed well within its 0.4 s request deadline. Copies of them the peer still sends are dropped without another
/// disconnect. Each peer is closed for a second hello and keeps its socket.
BOOST_AUTO_TEST_CASE( requests_of_closing_peer_handed_back_test )
{
  const uint32_t count = 10;
  const std::vector< block_ptr > chain = generate_chain( count + 1 );
  const std::vector< block_ptr > synced( chain.begin(), chain.begin() + count );
  // the withholding peers must not be closed for ignoring requests before the case closes them
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( fc::seconds( 120 ).count() ) );
  run( [&]()
  {
    auto sync_withholder = make_peer( "sync source that withholds blocks" );
    sync_withholder->serve_blocks( synced );
    sync_withholder->ignore( fetch_items_message_type );
    sync_withholder->keep_open_when_asked_to_close();
    connect_active( *sync_withholder );
    BOOST_REQUIRE( sync_withholder->wait_for( fetch_items_message_type, reply_timeout ) );

    auto sync_source = make_peer( "sync source" );
    sync_source->serve_blocks( synced );
    connect_active( *sync_source );
    fc::usleep( quiet_period );
    BOOST_REQUIRE_EQUAL( get_block_num(), 0u );

    sync_withholder->send_hello();
    BOOST_REQUIRE( sync_withholder->wait_for( closing_connection_message_type, reply_timeout ) );
    BOOST_CHECK_MESSAGE( head_reaches( count, fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT / 2 ) ), "head is " << get_block_num() );
    sync_withholder->send( block_message( chain[ 0 ] ) );
    BOOST_REQUIRE( wait_until( [&]() { return sync_source->in_sync(); }, reply_timeout ) );

    const block_ptr& live_block = chain[ count ];
    auto live_withholder = make_peer( "advertiser that withholds the block" );
    live_withholder->provide_blocks( { live_block } );
    live_withholder->ignore( fetch_items_message_type );
    live_withholder->keep_open_when_asked_to_close();
    connect_active( *live_withholder );
    auto live_source = connect_live_peer( "second advertiser", chain );
    live_withholder->advertise( block_message_type, { item_hash_t( live_block->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *live_withholder, live_block->get_block_id() ) != 0; }, reply_timeout ) );
    live_source->advertise( block_message_type, { item_hash_t( live_block->get_block_id() ) } );
    live_withholder->send_hello();
    BOOST_REQUIRE( live_withholder->wait_for( closing_connection_message_type, reply_timeout ) );
    BOOST_CHECK_MESSAGE( head_reaches( count + 1, fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT / 2 ) ), "head is " << get_block_num() );
    live_withholder->send( block_message( live_block ) );

    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( sync_withholder->count( closing_connection_message_type ), 1u );
    BOOST_CHECK_EQUAL( live_withholder->count( closing_connection_message_type ), 1u );
    BOOST_CHECK( head_block_id() == live_block->get_block_id() );
  } );
}

/// B5e: a block whose peer closed the connection while the chain was still busy with an earlier block, and which the
/// chain then rejects, leaves no connection behind: the peer that left is in no list of the node, closing or other
/// (counted through get_info()), and the node's other peer stays
BOOST_AUTO_TEST_CASE( rejected_block_of_departed_peer_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0 && inactive_connections() == 0; }, reply_timeout ) );
    chain_stall stall( *db, get_chain_plugin(), 6 );

    auto staying = connect_live_peer( "peer of the block the chain is held in", chain );
    staying->advertise( block_message_type, { item_hash_t( chain[ 5 ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );

    // not after its parent, so it fails when applied
    const block_ptr bad = with_timestamp( chain[ 6 ], chain[ 5 ]->get_block_header().timestamp, init_account_priv_key );
    auto leaving = make_peer( "peer that leaves while its block waits for the chain" );
    leaving->provide_blocks( { bad } );
    connect_active( *leaving );
    leaving->advertise( block_message_type, { item_hash_t( bad->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *leaving, bad->get_block_id() ) != 0; }, reply_timeout ) );
    // the delivery reaches the node and waits for the chain
    fc::usleep( fc::seconds( 1 ) );
    leaving->close();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 1 && inactive_connections() == 0; }, reply_timeout ) );
    BOOST_REQUIRE( stall.holding() );
    stall.open();

    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    // the chain rejects the bad block once it applied block 6
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( get_block_num(), 6u );
    BOOST_CHECK_EQUAL( inactive_connections(), 0u );
    BOOST_CHECK( node_lists( *staying ) );
    BOOST_CHECK_EQUAL( number_of_connections(), 1u );
  } );
}

/// B6: a peer that stops reading while the node has replies for it is disconnected once more than
/// GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES wait to be sent, and other peers are unaffected. The peer stops
/// reading by not returning from its handler of the first reply, and keeps asking for the ids of all 300 blocks
/// (6 kB a reply) until the socket buffers between them are full and the node's queue overflows.
BOOST_AUTO_TEST_CASE( send_queue_limit_test )
{
  start_node();
  run( [&]()
  {
    schedule_blocks( 300 );
    auto bystander = make_peer( "bystander" );
    connect_active( *bystander );
    auto stalled = make_peer( "peer that stops reading" );
    connect_active( *stalled );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *stalled ); }, reply_timeout ) );

    std::atomic< bool > resume = false;
    BOOST_SCOPE_EXIT( &resume ) { resume = true; } BOOST_SCOPE_EXIT_END
    stalled->on( blockchain_item_ids_inventory_message_type, [&resume]( test_peer&, const message& )
    {
      while( !resume )
        fc::usleep( fc::milliseconds( 20 ) );
    } );
    // the node lists the connection for a moment after closing it on the overflow; listing it must not fail meanwhile
    const fetch_blockchain_item_ids_message request( block_message_type, {} );
    bool dropped = false;
    for( int sent = 0; sent < 20000 && !dropped; sent += 500 )
    {
      for( int i = 0; i < 500; ++i )
        stalled->send( request );
      dropped = wait_until( [&]() { return !node_lists( *stalled ); }, fc::milliseconds( 200 ) );
    }
    BOOST_REQUIRE_MESSAGE( dropped, "the node kept a peer that doesn't read" );
    resume = true;
    BOOST_CHECK( stalled->wait_closed( reply_timeout ) );
    require_kept( *bystander );
    BOOST_CHECK( node_lists( *bystander ) );
  } );
}

/// B7 (T): a peer that stops reading while the node has replies for it, and keeps sending it time requests so it
/// doesn't look idle, is disconnected once nothing has been written to it for GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC,
/// though its send queue never overflows. A peer that stops reading as long, less a few seconds, and then reads again
/// is kept. Each stops reading by not returning from its handler of a reply, and asks for the ids of all 300 blocks
/// (6 kB a reply) a few at a time until the node has written nothing to it for half a second, which leaves far less
/// than GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES queued. The node's head advances throughout: a sync restart on a
/// stalled head (GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC) would ask the stalled peer for ids it never answers and close
/// it for that instead.
BOOST_AUTO_TEST_CASE( slow_reader_test )
{
  start_node();
  run( [&]()
  {
    schedule_blocks( 300 );
    auto stalled = make_peer( "peer that stops reading" );
    auto brief = make_peer( "peer that stops reading for a while" );
    std::atomic< bool > stalled_reads = false;
    std::atomic< bool > brief_reads = false;
    BOOST_SCOPE_EXIT( &stalled_reads, &brief_reads ) { stalled_reads = true; brief_reads = true; } BOOST_SCOPE_EXIT_END
    const auto stop_reading = []( test_peer& peer, std::atomic< bool >& reads )
    {
      peer.on( blockchain_item_ids_inventory_message_type, [&reads]( test_peer&, const message& )
      {
        while( !reads )
          fc::usleep( fc::milliseconds( 20 ) );
      } );
    };
    connect_active( *stalled );
    connect_active( *brief );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *stalled ) && node_lists( *brief ); }, reply_timeout ) );
    stop_reading( *stalled, stalled_reads );
    stop_reading( *brief, brief_reads );

    const auto bytes_sent_to = [&]( const test_peer& peer )
    {
      for( const hive::plugins::p2p::api_peer_status& status : p2p().get_connected_peers() )
        if( status.host == peer.endpoint() )
          return status.info[ "bytessent" ].as_uint64();
      BOOST_FAIL( "the node does not list the peer" );
      return uint64_t( 0 );
    };
    fc::time_point last_block_time = fc::time_point::now();
    const auto advance_head = [&]()
    {
      if( fc::time_point::now() - last_block_time < fc::seconds( 10 ) )
        return;
      schedule_block();
      last_block_time = fc::time_point::now();
    };
    const fetch_blockchain_item_ids_message ids_request( block_message_type, {} );
    std::vector< test_peer* > filling = { stalled.get(), brief.get() };
    std::map< test_peer*, uint64_t > last_sent;
    std::map< test_peer*, int > unchanged;
    std::map< test_peer*, fc::time_point > stalled_at;
    const fc::time_point fill_deadline = fc::time_point::now() + fc::seconds( 60 );
    while( !filling.empty() && fc::time_point::now() < fill_deadline )
    {
      advance_head();
      for( test_peer* peer : filling )
        for( int i = 0; i < 10; ++i )
          peer->send( ids_request );
      fc::usleep( fc::milliseconds( 100 ) );
      for( auto peer = filling.begin(); peer != filling.end(); )
      {
        const uint64_t sent = bytes_sent_to( **peer );
        unchanged[ *peer ] = sent == last_sent[ *peer ] ? unchanged[ *peer ] + 1 : 0;
        last_sent[ *peer ] = sent;
        if( unchanged[ *peer ] < 5 )
          ++peer;
        else
        {
          stalled_at[ *peer ] = fc::time_point::now();
          peer = filling.erase( peer );
        }
      }
    }
    BOOST_REQUIRE_MESSAGE( filling.empty(), "the node kept writing to a peer that doesn't read" );

    // the stalled peer's read loop waits in its handler, so it is the node that tells when it dropped the peer
    const fc::time_point latest = stalled_at[ stalled.get() ] + fc::seconds( GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC + 15 );
    const fc::time_point brief_resumes = stalled_at[ brief.get() ] + fc::seconds( GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC - 10 );
    while( node_lists( *stalled ) && fc::time_point::now() < latest )
    {
      advance_head();
      stalled->send( current_time_request_message( fc::time_point::now() ) );
      brief->send( current_time_request_message( fc::time_point::now() ) );
      if( fc::time_point::now() >= brief_resumes )
        brief_reads = true;
      fc::usleep( fc::seconds( 1 ) );
    }
    const fc::time_point dropped_at = fc::time_point::now();
    BOOST_REQUIRE_MESSAGE( !node_lists( *stalled ), "the node kept a peer that doesn't read" );
    BOOST_CHECK_GT( get_block_num(), 300u );
    BOOST_CHECK_GE( ( dropped_at - stalled_at[ stalled.get() ] ).count(), fc::seconds( GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC - 5 ).count() );
    stalled_reads = true;
    BOOST_CHECK( stalled->wait_closed( reply_timeout ) );
    BOOST_CHECK( brief_reads );
    require_kept( *brief );
    BOOST_CHECK( node_lists( *brief ) );
  } );
}

/// B8: every message in a peer's send queue counts GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES beside its body, so a peer
/// that stops reading and keeps sending requests with an empty body whose replies are nearly empty too (address
/// requests, answered with no addresses as peer advertising is disabled) is disconnected once its queue passes
/// GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, long before the slow-reader rule would drop it, though the replies
/// queued hold far fewer bytes than the limit. It stops reading as in B7, until the node has written nothing to it for
/// half a second.
BOOST_AUTO_TEST_CASE( empty_replies_fill_the_send_queue_test )
{
  start_node( R"("peer_advertising_disabled":true)" );
  run( [&]()
  {
    schedule_blocks( 300 );
    auto stalled = make_peer( "peer that stops reading" );
    std::atomic< bool > reads = false;
    BOOST_SCOPE_EXIT( &reads ) { reads = true; } BOOST_SCOPE_EXIT_END
    connect_active( *stalled );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *stalled ); }, reply_timeout ) );
    stalled->on( blockchain_item_ids_inventory_message_type, [&reads]( test_peer&, const message& )
    {
      while( !reads )
        fc::usleep( fc::milliseconds( 20 ) );
    } );

    const fetch_blockchain_item_ids_message ids_request( block_message_type, {} );
    uint64_t last_sent = 0;
    int unchanged = 0;
    const fc::time_point fill_deadline = fc::time_point::now() + fc::seconds( 60 );
    while( unchanged < 5 && fc::time_point::now() < fill_deadline )
    {
      for( int i = 0; i < 10; ++i )
        stalled->send( ids_request );
      fc::usleep( fc::milliseconds( 100 ) );
      const uint64_t sent = peer_info( *stalled )[ "bytessent" ].as_uint64();
      unchanged = sent == last_sent ? unchanged + 1 : 0;
      last_sent = sent;
    }
    BOOST_REQUIRE_MESSAGE( unchanged >= 5, "the node kept writing to a peer that doesn't read" );
    const fc::time_point stalled_at = fc::time_point::now();

    // four times as many replies as the queue holds with their overhead, a few bytes each without it
    const size_t requests = 4 * GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES / GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES;
    bool dropped = false;
    for( size_t sent = 0; sent < requests && !dropped; sent += 500 )
    {
      for( int i = 0; i < 500; ++i )
        stalled->send( address_request_message() );
      // paced, so the node reads them as fast as they come and the peer's own queue stays short
      dropped = wait_until( [&]() { return !node_lists( *stalled ); }, fc::milliseconds( 20 ) );
    }
    BOOST_REQUIRE_MESSAGE( dropped || wait_until( [&]() { return !node_lists( *stalled ); }, reply_timeout ),
                           "the node kept a peer whose replies filled its send queue" );
    BOOST_CHECK_LT( ( fc::time_point::now() - stalled_at ).count(), fc::seconds( GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC / 2 ).count() );
    reads = true;
    BOOST_CHECK( stalled->wait_closed( reply_timeout ) );
  } );
}

// ---------------------------------------------------------------------------------------------------------
// C. Node as a server
// ---------------------------------------------------------------------------------------------------------

/// C1: fetch_blockchain_item_ids is answered with the ids after the newest block of the synopsis the node
/// has: from block 1 for an empty synopsis, just the head when the synopsis ends there, nothing when it
/// knows none of them
BOOST_AUTO_TEST_CASE( fetch_blockchain_item_ids_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t blocks = 20;
    schedule_blocks( blocks );
    BOOST_REQUIRE_EQUAL( get_block_num(), blocks );

    auto peer = make_peer( "asking peer" );
    connect_active( *peer );
    const auto ask = [&]( const std::vector< item_hash_t >& synopsis )
    {
      return request< blockchain_item_ids_inventory_message >( *peer, fetch_blockchain_item_ids_message( block_message_type, synopsis ) );
    };

    blockchain_item_ids_inventory_message reply = ask( {} );
    BOOST_REQUIRE_EQUAL( reply.item_hashes_available.size(), blocks );
    BOOST_CHECK( reply.item_hashes_available.front() == block_id( 1 ) );
    BOOST_CHECK( reply.item_hashes_available.back() == block_id( blocks ) );
    BOOST_CHECK_EQUAL( reply.total_remaining_item_count, 0u );

    reply = ask( { block_id( 5 ), block_id( blocks ) } );
    BOOST_REQUIRE_EQUAL( reply.item_hashes_available.size(), 1u );
    BOOST_CHECK( reply.item_hashes_available.front() == block_id( blocks ) );

    const item_hash_t unknown = fc::ripemd160::hash( std::string( "unknown block" ) );
    reply = ask( { block_id( 5 ), block_id( 10 ), unknown } );
    BOOST_REQUIRE_EQUAL( reply.item_hashes_available.size(), blocks - 9 );
    BOOST_CHECK( reply.item_hashes_available.front() == block_id( 10 ) );

    reply = ask( { unknown } );
    BOOST_CHECK( reply.item_hashes_available.empty() );
    require_kept( *peer );
  } );
}

/// C2: blocks are served by id, in the form the peer understands: compressed to a peer of the current
/// protocol, uncompressed to a protocol 106 peer; unknown ids are answered with item_not_available
BOOST_AUTO_TEST_CASE( fetch_blocks_test )
{
  start_node();
  run( [&]()
  {
    schedule_blocks( 5 );

    auto current = make_peer( "current peer" );
    connect_active( *current );
    current->send( fetch_items_message( block_message_type, { block_id( 3 ), block_id( 4 ) } ) );
    BOOST_REQUIRE( current->wait_for( compressed_block_message_type, reply_timeout, 2 ) );
    BOOST_CHECK_EQUAL( current->count( block_message_type ), 0u );

    auto old = make_peer( "protocol 106 peer" );
    old->hello().core_protocol_version = GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION;
    connect_active( *old );
    old->send( fetch_items_message( block_message_type, { block_id( 2 ) } ) );
    BOOST_REQUIRE( old->wait_for( block_message_type, reply_timeout ) );
    const block_message delivered = old->received( block_message_type ).front().msg.as_block_message();
    BOOST_CHECK( delivered.full_block->get_block_id() == block_id( 2 ) );
    BOOST_CHECK_EQUAL( old->count( compressed_block_message_type ), 0u );

    const item_hash_t unknown = fc::ripemd160::hash( std::string( "unknown block" ) );
    const item_not_available_message not_available =
      request< item_not_available_message >( *current, fetch_items_message( block_message_type, { unknown } ) );
    BOOST_CHECK( not_available.requested_item.item_hash == unknown );
    require_kept( *current );
    require_kept( *old );
  } );
}

/// C2, D16, category 2 (protocol versions): each peer gets blocks in its own form. The node advertises a block it
/// produced by block id to current peers and by legacy block message hash to a protocol 106 peer, and serves the
/// block by that name: uncompressed to the protocol 106 peer, compressed to the current ones, using a dictionary
/// only for the peer that reported having one.
BOOST_AUTO_TEST_CASE( block_forms_by_protocol_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto plain = make_peer( "current peer without dictionaries" );
    connect_in_sync( *plain );
    auto with_dictionary = make_peer( "current peer with dictionaries" );
    const std::optional< uint8_t > dictionary = hive::chain::get_last_available_zstd_compression_dictionary_number();
    BOOST_REQUIRE( dictionary );
    with_dictionary->hello().last_available_zstd_compression_dictionary_number = *dictionary;
    connect_in_sync( *with_dictionary );
    auto old = make_peer( "protocol 106 peer" );
    old->hello().core_protocol_version = GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION;
    connect_in_sync( *old );

    const uint32_t next = get_block_num() + 1;
    wait_for_block_num( next );
    const block_ptr produced = get_block_reader().get_block_by_number( next );
    const block_id_type id = produced->get_block_id();
    const item_hash_t legacy_hash = produced->get_legacy_block_message_hash();
    BOOST_REQUIRE( wait_until( [&]()
    {
      return block_advertised( *plain, id ) && block_advertised( *with_dictionary, id ) && block_advertised( *old, legacy_hash );
    }, reply_timeout ) );
    BOOST_CHECK( !block_advertised( *old, id ) );
    BOOST_CHECK( !block_advertised( *plain, legacy_hash ) );

    old->request_blocks( { legacy_hash } );
    BOOST_REQUIRE( old->wait_for( block_message_type, reply_timeout ) );
    BOOST_CHECK( old->blocks_received() == std::vector< block_id_type >{ id } );
    BOOST_CHECK_EQUAL( old->count( compressed_block_message_type ), 0u );

    for( test_peer* peer : { plain.get(), with_dictionary.get() } )
    {
      peer->request_blocks( { id } );
      BOOST_REQUIRE( peer->wait_for( compressed_block_message_type, reply_timeout ) );
      BOOST_CHECK( peer->blocks_received() == std::vector< block_id_type >{ id } );
      BOOST_CHECK_EQUAL( peer->count( block_message_type ), 0u );
    }
    BOOST_CHECK( !compressed_with_dictionary( plain->received( compressed_block_message_type ).front().msg ) );
    const message with = with_dictionary->received( compressed_block_message_type ).front().msg;
    BOOST_REQUIRE( compressed_with_dictionary( with ) );
    BOOST_CHECK_LE( static_cast< uint8_t >( with.data[ 1 ] ), *dictionary );
  } );
}

/// C4: fetch_items for an item type other than block or transaction throws in the node, which ends the
/// connection without a closing message. Documents current behaviour (see the result of #1093).
BOOST_AUTO_TEST_CASE( fetch_items_unknown_type_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "odd peer" );
    connect_active( *peer );
    peer->send( fetch_items_message( current_time_request_message_type, { fc::ripemd160::hash( std::string( "anything" ) ) } ) );
    BOOST_REQUIRE( peer->wait_closed( reply_timeout ) );
    BOOST_CHECK( !peer->closing_message() );
  } );
}

/// C4: a fetch_items asking for more blocks than GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST or more transactions
/// than GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST ends the connection; a request of exactly that size is served
BOOST_AUTO_TEST_CASE( fetch_items_cap_test )
{
  start_node();
  run( [&]()
  {
    schedule_blocks( 3 );
    const auto unknown_ids = []( size_t count )
    {
      std::vector< item_hash_t > ids;
      for( size_t i = 0; i < count; ++i )
        ids.push_back( fc::ripemd160::hash( "unknown item " + std::to_string( i ) ) );
      return ids;
    };

    auto blocks_at_cap = make_peer( "peer asking for the most blocks" );
    connect_active( *blocks_at_cap );
    std::vector< item_hash_t > blocks = unknown_ids( GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST - 1 );
    blocks.insert( blocks.begin(), block_id( 2 ) );
    blocks_at_cap->send( fetch_items_message( block_message_type, blocks ) );
    BOOST_REQUIRE( blocks_at_cap->wait_for( compressed_block_message_type, reply_timeout ) );
    BOOST_REQUIRE( blocks_at_cap->wait_for( item_not_available_message_type, reply_timeout, GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST - 1 ) );

    auto transactions_at_cap = make_peer( "peer asking for the most transactions" );
    connect_active( *transactions_at_cap );
    transactions_at_cap->send( fetch_items_message( trx_message_type, unknown_ids( GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST ) ) );
    BOOST_REQUIRE( transactions_at_cap->wait_for( item_not_available_message_type, reply_timeout, GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST ) );

    auto too_many_blocks = make_peer( "peer asking for too many blocks" );
    connect_active( *too_many_blocks );
    too_many_blocks->send( fetch_items_message( block_message_type, unknown_ids( GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST + 1 ) ) );
    require_closed_with( *too_many_blocks, "You asked for more items in one request than allowed" );
    BOOST_CHECK_EQUAL( too_many_blocks->count( item_not_available_message_type ), 0u );

    auto too_many_transactions = make_peer( "peer asking for too many transactions" );
    connect_active( *too_many_transactions );
    too_many_transactions->send( fetch_items_message( trx_message_type, unknown_ids( GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST + 1 ) ) );
    require_closed_with( *too_many_transactions, "You asked for more items in one request than allowed" );
    BOOST_CHECK_EQUAL( too_many_transactions->count( item_not_available_message_type ), 0u );

    require_kept( *blocks_at_cap );
    require_kept( *transactions_at_cap );
  } );
}

/// C4: a peer asking for more blocks in one request than the node's own requests do (GRAPHENE_NET_MAX_BLOCKS_PER_FETCH_
/// REQUEST), as a released node syncing with maximum_blocks_per_peer_during_syncing set to twice that does, syncs the
/// chain from the node: each block of each request is delivered, in order, none is answered with item_not_available
/// (which a released node takes as a sync block the peer lost, and disconnects for), and the connection is kept.
BOOST_AUTO_TEST_CASE( block_request_above_own_request_size_served_whole_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t per_request = 2 * GRAPHENE_NET_MAX_BLOCKS_PER_FETCH_REQUEST;
    BOOST_REQUIRE_LE( per_request, GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST );
    const uint32_t blocks = per_request + 50;
    schedule_blocks( blocks );
    BOOST_REQUIRE_EQUAL( get_block_num(), blocks );

    auto syncing = make_peer( "peer asking for twice the node's request size" );
    connect_active( *syncing );
    std::vector< block_id_type > requested;
    for( uint32_t first = 1; first <= blocks; first += per_request )
    {
      std::vector< item_hash_t > request;
      for( uint32_t num = first; num < first + per_request && num <= blocks; ++num )
      {
        request.push_back( block_id( num ) );
        requested.push_back( block_id( num ) );
      }
      syncing->request_blocks( request );
      BOOST_REQUIRE_MESSAGE( syncing->wait_for( compressed_block_message_type, reply_timeout, requested.size() ),
                             "received " << syncing->count( compressed_block_message_type ) << " of " << requested.size() <<
                             " blocks, " << syncing->count( item_not_available_message_type ) << " not available" );
    }
    BOOST_CHECK( syncing->blocks_received() == requested );
    BOOST_CHECK( syncing->blocks_not_available().empty() );
    require_kept( *syncing );
  } );
}

/// C5: current_time_request is answered with the request time echoed and the node's times filled in
BOOST_AUTO_TEST_CASE( current_time_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "clock peer" );
    connect_active( *peer );
    const fc::time_point sent = fc::time_point::now();
    const current_time_reply_message reply = request< current_time_reply_message >( *peer, current_time_request_message( sent ) );
    const fc::time_point received = fc::time_point::now();
    BOOST_CHECK( reply.request_sent_time == sent );
    BOOST_CHECK( reply.request_received_time >= sent && reply.request_received_time <= received );
    BOOST_CHECK( reply.reply_transmitted_time >= reply.request_received_time && reply.reply_transmitted_time <= received );
  } );
}

/// C6: address_request is answered with the node's active connections it can name an endpoint for;
/// a peer that listens (non-zero inbound port at its address) is listed
BOOST_AUTO_TEST_CASE( address_request_test )
{
  start_node();
  run( [&]()
  {
    auto listed = make_peer( "listening peer" );
    const fc::ip::endpoint listening = listed->listen();
    p2p().add_node( listening );
    BOOST_REQUIRE( listed->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ) );

    auto asking = make_peer( "asking peer" );
    connect_active( *asking );
    const address_message reply = request< address_message >( *asking, address_request_message() );
    BOOST_CHECK( std::any_of( reply.addresses.begin(), reply.addresses.end(),
                              [&]( const address_info& a ) { return a.remote_endpoint == listening; } ) );
  } );
}

/// C6: with peer_advertising_disabled the node answers address_request with no addresses
BOOST_AUTO_TEST_CASE( address_request_advertising_disabled_test )
{
  start_node( R"("peer_advertising_disabled":true)" );
  run( [&]()
  {
    auto listed = make_peer( "listening peer" );
    p2p().add_node( listed->listen() );
    BOOST_REQUIRE( listed->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ) );

    auto asking = make_peer( "asking peer" );
    connect_active( *asking );
    const address_message reply = request< address_message >( *asking, address_request_message() );
    BOOST_CHECK( reply.addresses.empty() );
    BOOST_CHECK( listed->received_as< address_message >().front().addresses.empty() );
  } );
}

/// C7: get_current_connections_request is answered with the connections, the asking one included; a
/// get_current_connections_reply is ignored undecoded
BOOST_AUTO_TEST_CASE( current_connections_test )
{
  start_node();
  run( [&]()
  {
    auto other = make_peer( "other peer" );
    connect_active( *other );
    auto asking = make_peer( "asking peer" );
    connect_active( *asking );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 2; }, reply_timeout ) );
    const get_current_connections_reply_message reply =
      request< get_current_connections_reply_message >( *asking, get_current_connections_request_message() );
    BOOST_CHECK_EQUAL( reply.current_connections.size(), 2u );
    for( const test_peer* peer : { other.get(), asking.get() } )
      BOOST_CHECK( std::any_of( reply.current_connections.begin(), reply.current_connections.end(),
                                [&]( const current_connection_data& c ) { return c.node_id == peer->node_id(); } ) );

    // the node never asks for the connections, so a reply is ignored undecoded, whatever it holds
    other->send_raw( get_current_connections_reply_message_type, garbage( 40 ) );
    other->send( reply );
    require_kept( *other );
    request< current_time_reply_message >( *other, current_time_request_message( fc::time_point::now() ) );
  } );
}

/// C8: asked to check whether another node is reachable, the node dials the endpoint: connection_successful
/// when a node with the given id answers there, unable_to_connect when nothing listens. The checked node does not
/// become a peer to dial: the node closes the test connection without answering its hello, and keeps no record of it
BOOST_AUTO_TEST_CASE( check_firewall_test )
{
  start_node();
  run( [&]()
  {
    auto asking = make_peer( "asking peer" );
    connect_active( *asking );

    auto reachable = make_peer( "reachable peer" );
    const fc::ip::endpoint listening = reachable->listen();
    check_firewall_message check;
    check.node_id = reachable->node_id();
    check.endpoint_to_check = listening;
    check_firewall_reply_message reply = request< check_firewall_reply_message >( *asking, check );
    BOOST_CHECK( reply.endpoint_checked == listening );
    BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::connection_successful ) );
    BOOST_REQUIRE( reachable->wait_closed( reply_timeout ) );
    BOOST_CHECK( !reachable->accepted() );
    const std::vector< potential_peer_record > known = p2p().get_potential_peers();
    BOOST_CHECK( std::none_of( known.begin(), known.end(),
                               [&]( const potential_peer_record& record ) { return record.endpoint == listening; } ) );

    fc::ip::endpoint unused;
    {
      fc::tcp_server server;
      server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
      unused = server.get_local_endpoint();
    }
    check.node_id = make_peer( "absent peer" )->node_id();
    check.endpoint_to_check = unused;
    reply = request< check_firewall_reply_message >( *asking, check );
    BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::unable_to_connect ) );
    require_kept( *asking );
  } );
}

// ---------------------------------------------------------------------------------------------------------
// D. Node as a client in live mode
// ---------------------------------------------------------------------------------------------------------

/// D2: a node that is not at live sync doesn't fetch advertised transactions
BOOST_AUTO_TEST_CASE( transactions_ignored_out_of_live_sync_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "advertising peer" );
    connect_active( *peer );
    const item_hash_t hash = fc::ripemd160::hash( std::string( "some transaction" ) );
    peer->advertise( { hash } );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( peer->count( fetch_items_message_type ), 0u );
    BOOST_CHECK( !peer->closed() );
  } );
}

/// D3: an inventory of an item type other than block or transaction is ignored, the connection kept
BOOST_AUTO_TEST_CASE( inventory_of_unknown_type_test )
{
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "odd peer" );
    connect_active( *peer );
    peer->advertise( current_time_request_message_type, { fc::ripemd160::hash( std::string( "anything" ) ) } );
    require_kept( *peer );
    BOOST_CHECK_EQUAL( peer->count( fetch_items_message_type ), 0u );
  } );
}

/// D1, D4, D9: on a producing node a transaction advertised and delivered when asked for is included in a
/// block; a transaction nobody asked for ends the connection, and so does a second copy of a requested one;
/// item_not_available for an item the node never asked for is ignored
BOOST_AUTO_TEST_CASE( live_transaction_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::mutex included_mutex;
    std::set< transaction_id_type > included;
    auto block_conn = db->add_post_apply_block_handler( [&]( const block_notification& note )
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      for( const full_transaction_ptr& transaction : note.full_block->get_full_transactions() )
        included.insert( transaction->get_transaction_id() );
    }, get_chain_plugin(), 0 );
    BOOST_SCOPE_EXIT( &block_conn ) { hive::utilities::disconnect_signal( block_conn ); } BOOST_SCOPE_EXIT_END

    auto peer = make_peer( "delivering peer" );
    connect_active( *peer );
    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "delivered",
                                                            get_default_expiration() );
    peer->provide( { transaction } );
    peer->advertise( { transaction->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]()
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      return included.count( transaction->get_transaction_id() ) != 0;
    }, fc::seconds( 30 ) ) );
    BOOST_CHECK( peer->was_requested( transaction->get_legacy_transaction_message_hash() ) );

    peer->send( item_not_available_message( item_id( trx_message_type, fc::ripemd160::hash( std::string( "never asked for" ) ) ) ) );
    require_kept( *peer );

    const full_transaction_ptr unrequested = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "unrequested",
                                                             get_default_expiration() );
    peer->send( trx_message( unrequested ) );
    require_closed_with( *peer, "You sent me a message that I didn't request" );

    auto repeating = make_peer( "repeating peer" );
    repeating->answer_twice( fetch_items_message_type );
    connect_active( *repeating );
    const full_transaction_ptr twice = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "delivered twice",
                                                       get_default_expiration() );
    repeating->provide( { twice } );
    repeating->advertise( { twice->get_legacy_transaction_message_hash() } );
    require_closed_with( *repeating, "You sent me a message that I didn't request" );
  } );
}

/// D6: a block nobody asked for ends the connection
BOOST_AUTO_TEST_CASE( unrequested_block_test )
{
  const std::vector< block_ptr > chain = generate_chain( 3 );
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "pushy peer" );
    connect_active( *peer );
    peer->send( block_message( chain[ 0 ] ) );
    require_closed_with( *peer, "You sent me a block that I didn't ask for" );
  } );
}

/// Neither form of an unrequested block holding a signed transaction gets its transaction pre-processed: with the
/// worker threads recovering the signatures of block transactions, none is recovered for it
BOOST_AUTO_TEST_CASE( unrequested_block_transactions_not_preprocessed_test )
{
  const std::vector< block_ptr > chain = generate_chain( 1 );
  start_node();
  thread_pool->set_p2p_force_validate();
  run( [&]()
  {
    const auto with_transfer = [&]( const std::string& memo )
    {
      const full_transaction_ptr transfer = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), memo,
                                                            get_default_expiration() );
      BOOST_REQUIRE_EQUAL( transfer->get_transaction().signatures.size(), 1u );
      return hive::chain::full_block_type::create_from_block_header_and_transactions( chain[ 0 ]->get_block_header(), { transfer },
                                                                                       &init_account_priv_key );
    };
    const block_ptr plain = with_transfer( "plain" );
    const block_ptr compressed = with_transfer( "compressed" );
    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();

    auto plain_peer = make_peer( "pushy plain peer" );
    connect_active( *plain_peer );
    plain_peer->send( block_message( plain ) );
    require_closed_with( *plain_peer, "You sent me a block that I didn't ask for" );

    auto compressed_peer = make_peer( "pushy compressed peer" );
    connect_active( *compressed_peer );
    compressed_peer->send( message( compressed->get_compressed_block() ) );
    require_closed_with( *compressed_peer, "You sent me a block that I didn't ask for" );

    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );

    // the same signature is recovered for a copy of the transaction, so the count would show one
    const full_transaction_ptr copy = hive::chain::full_transaction_type::create_from_serialized_transaction(
      plain->get_full_transactions().front()->get_serialized_transaction().begin,
      plain->get_full_transactions().front()->get_transaction_size(), false );
    copy->get_signature_keys();
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before + 1 );
  } );
}

/// D10 (T): a transaction request that is ignored ends the connection once active_ignored_request_timeout
/// (2 s here) passes; one answered well inside it doesn't
BOOST_AUTO_TEST_CASE( ignored_transaction_request_test )
{
  const fc::microseconds timeout = fc::seconds( 2 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ), true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto slow = make_peer( "slow but in time peer" );
    slow->answer_after( fetch_items_message_type, fc::microseconds( timeout.count() / 3 ) );
    connect_active( *slow );
    const full_transaction_ptr answered = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "answered",
                                                          get_default_expiration() );
    slow->provide( { answered } );
    slow->advertise( { answered->get_legacy_transaction_message_hash() } );

    auto silent = make_peer( "silent peer" );
    connect_active( *silent );
    const item_hash_t withheld = fc::ripemd160::hash( std::string( "withheld transaction" ) );
    silent->advertise( { withheld } );
    BOOST_REQUIRE( silent->wait_for( fetch_items_message_type, reply_timeout ) );
    const fc::time_point requested = silent->received( fetch_items_message_type ).front().time;

    BOOST_REQUIRE( silent->wait_closed( timeout + fc::seconds( 1 + 10 ) ) );
    BOOST_CHECK_GE( ( silent->closed_at() - requested ).count(), timeout.count() - fc::milliseconds( 100 ).count() );

    BOOST_REQUIRE( slow->wait_for( fetch_items_message_type, reply_timeout ) );
    fc::usleep( timeout + fc::seconds( 2 ) );
    BOOST_CHECK( !slow->closed() );
  } );
}

/// D16: the node advertises the blocks it produces to an in-sync peer by block id
BOOST_AUTO_TEST_CASE( block_advertisement_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    auto peer = make_peer( "listening peer" );
    connect_in_sync( *peer );
    const uint32_t next = get_block_num() + 1;
    wait_for_block_num( next );
    const block_id_type id = block_id( next );
    BOOST_REQUIRE( wait_until( [&]()
    {
      for( const item_ids_inventory_message& inventory : peer->received_as< item_ids_inventory_message >() )
        if( inventory.item_type == block_message_type &&
            std::find( inventory.item_hashes_available.begin(), inventory.item_hashes_available.end(), id ) != inventory.item_hashes_available.end() )
          return true;
      return false;
    }, reply_timeout ) );
  } );
}

/// The witness plugin hands its blocks to the p2p layer without waiting for the node's thread, although the chain's
/// writer does that under its write lock: while that thread is held, blocks are still produced, and once it is free,
/// the ones produced meanwhile are advertised to an in-sync peer, the older one no later than the newer one
BOOST_AUTO_TEST_CASE( own_blocks_handed_over_without_waiting_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    auto observer = make_peer( "listening peer" );
    connect_in_sync( *observer );

    const auto hold = fc::shared_ptr< p2p_thread_hold >( new p2p_thread_hold() );
    fc::logger sync_logger = fc::logger::get( "sync" );
    const fc::log_level sync_level = sync_logger.get_log_level();
    sync_logger.add_appender( hold );
    sync_logger.set_log_level( fc::log_level::info );
    // the hold stays installed (removing it could race with a log call), but open and with the logger back at its level
    BOOST_SCOPE_EXIT( &hold, &sync_logger, sync_level )
    {
      hold->open();
      sync_logger.set_log_level( sync_level );
    } BOOST_SCOPE_EXIT_END

    // read from the block storage, not the chain's state: a writer waiting for the held thread would keep its write lock
    const auto stored_head = [&]() { return get_block_reader().head_block_num(); };
    hold->arm();
    auto arriving = make_peer( "peer whose arrival holds the node's thread" );
    arriving->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return hold->holding(); }, reply_timeout ), "the node's thread was not held" );
    const uint32_t held_at = stored_head();
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stored_head() >= held_at + 2; }, fc::seconds( 4 * HIVE_BLOCK_INTERVAL ) ),
                           "head is " << stored_head() << ", " << held_at << " when the node's thread was held" );
    BOOST_REQUIRE( hold->holding() );
    hold->open();

    const block_id_type older = block_id( held_at + 1 );
    const block_id_type newer = block_id( held_at + 2 );
    BOOST_REQUIRE( wait_until( [&]() { return block_advertised( *observer, older ) && block_advertised( *observer, newer ); }, reply_timeout ) );
    const std::vector< item_ids_inventory_message > inventories = observer->received_as< item_ids_inventory_message >();
    const auto first_advertising = [&]( const block_id_type& id )
    {
      return std::find_if( inventories.begin(), inventories.end(), [&]( const item_ids_inventory_message& inventory )
      {
        return std::find( inventory.item_hashes_available.begin(), inventory.item_hashes_available.end(), id ) != inventory.item_hashes_available.end();
      } );
    };
    BOOST_CHECK( first_advertising( older ) <= first_advertising( newer ) );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *arriving ); }, reply_timeout ) );
  } );
}

/// D5: requested transactions that the chain rejects - signed with the wrong key, expired, or already in a block -
/// cost the peer nothing: the connection is kept, none of them is included or relayed, and none is fetched again
/// when advertised again, as the node remembers recently failed items. A valid transaction delivered with them is
/// included and relayed.
BOOST_AUTO_TEST_CASE( invalid_transactions_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::mutex included_mutex;
    std::set< transaction_id_type > included;
    auto block_conn = db->add_post_apply_block_handler( [&]( const block_notification& note )
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      for( const full_transaction_ptr& transaction : note.full_block->get_full_transactions() )
        included.insert( transaction->get_transaction_id() );
    }, get_chain_plugin(), 0 );
    BOOST_SCOPE_EXIT( &block_conn ) { hive::utilities::disconnect_signal( block_conn ); } BOOST_SCOPE_EXIT_END
    const auto is_included = [&]( const full_transaction_ptr& transaction )
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      return included.count( transaction->get_transaction_id() ) != 0;
    };
    const auto transfer = [&]( const std::string& memo, int64_t expires_in )
    {
      signed_transaction transaction;
      transfer_operation op;
      op.from = HIVE_INIT_MINER_NAME;
      op.to = HIVE_NULL_ACCOUNT;
      op.amount = ASSET( "0.001 TESTS" );
      op.memo = memo;
      transaction.operations.emplace_back( op );
      db->with_read_lock( [&]()
      {
        transaction.set_reference_block( db->head_block_id() );
        transaction.set_expiration( fc::time_point_sec( db->head_block_time().sec_since_epoch() + expires_in ) );
      } );
      return transaction;
    };

    const int64_t valid_for = get_default_expiration();
    const full_transaction_ptr expired_transaction = build_transaction( transfer( "expired", -HIVE_BLOCK_INTERVAL ) );
    const full_transaction_ptr wrongly_signed = full_transaction_type::create_from_signed_transaction( transfer( "wrongly signed", valid_for ),
                                                                                                       serialization_type::hf26, false );
    wrongly_signed->sign_transaction( { fc::ecc::private_key::generate() }, db->get_chain_id(), serialization_type::hf26 );
    const full_transaction_ptr duplicate = build_transaction( transfer( "already included", valid_for ) );
    // pushed to the chain directly, so the node's p2p message cache doesn't know it
    schedule_transaction( duplicate );
    BOOST_REQUIRE( wait_until( [&]() { return is_included( duplicate ); }, fc::seconds( 30 ) ) );
    const full_transaction_ptr valid = build_transaction( transfer( "valid", valid_for ) );
    const std::vector< full_transaction_ptr > invalid = { wrongly_signed, expired_transaction, duplicate };

    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );
    auto peer = make_peer( "delivering peer" );
    connect_active( *peer );
    std::vector< item_hash_t > hashes;
    for( const full_transaction_ptr& transaction : invalid )
      hashes.push_back( transaction->get_legacy_transaction_message_hash() );
    hashes.push_back( valid->get_legacy_transaction_message_hash() );
    peer->provide( invalid );
    peer->provide( { valid } );
    peer->advertise( hashes );
    BOOST_REQUIRE( wait_until( [&]() { return is_included( valid ); }, fc::seconds( 30 ) ) );
    BOOST_CHECK( wait_until( [&]() { return observer->was_advertised( hashes.back() ); }, reply_timeout ) );
    // the invalid ones were delivered with the valid one, so the node is done with them too; one more block
    wait_for_block_num( get_block_num() + 1 );

    hashes.pop_back();
    peer->advertise( hashes );
    require_kept( *peer );
    for( size_t i = 0; i < invalid.size(); ++i )
      BOOST_TEST_CONTEXT( "transaction " << i )
      {
        BOOST_CHECK_EQUAL( times_requested( *peer, hashes[ i ] ), 1u );
        BOOST_CHECK( !observer->was_advertised( hashes[ i ] ) );
        if( invalid[ i ] != duplicate )
          BOOST_CHECK( !is_included( invalid[ i ] ) );
      }
  } );
}

/// D7, D8, D14: block ids a current peer advertises are judged against the chain. A block the node has, a dead fork
/// (a block at or below its last irreversible block that is not its own) and a block implausibly far past its head
/// (more than GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS) are not fetched; the next block is, once, though it is
/// advertised again while its request is outstanding and after it arrived (#1004). A protocol 106 peer advertises
/// by legacy block message hash, and the block is fetched by that hash.
BOOST_AUTO_TEST_CASE( block_advertisements_test )
{
  // early in the chain a block becomes irreversible HIVE_MAX_WITNESSES blocks after it, so a few more give a dead fork
  const uint32_t synced = HIVE_MAX_WITNESSES + 3;
  const std::vector< block_ptr > chain = generate_chain( synced + 3 );
  start_node();
  run( [&]()
  {
    sync_node( chain, synced );
    const uint32_t last_irreversible = last_irreversible_block_num();
    BOOST_REQUIRE_GE( last_irreversible, 1u );

    auto peer = make_peer( "advertising peer" );
    peer->provide_blocks( chain );
    peer->answer_after( fetch_items_message_type, fc::milliseconds( 500 ) );
    connect_active( *peer );
    const block_id_type known = chain[ last_irreversible ]->get_block_id();
    const block_id_type dead_fork = fake_block_id( last_irreversible, "dead fork" );
    const block_id_type far_ahead = fake_block_id( synced + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1, "far ahead" );
    const block_id_type next = chain[ synced ]->get_block_id();
    peer->advertise( block_message_type, { known, dead_fork, far_ahead } );
    peer->advertise( block_message_type, { next } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *peer, next ) != 0; }, reply_timeout ) );
    peer->advertise( block_message_type, { next } );
    BOOST_REQUIRE( head_reaches( synced + 1 ) );
    peer->advertise( block_message_type, { next } );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( times_requested( *peer, next ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *peer, known ), 0u );
    BOOST_CHECK_EQUAL( times_requested( *peer, dead_fork ), 0u );
    BOOST_CHECK_EQUAL( times_requested( *peer, far_ahead ), 0u );

    auto old = make_peer( "protocol 106 peer" );
    old->hello().core_protocol_version = GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION;
    old->provide_blocks( chain );
    connect_active( *old );
    const item_hash_t legacy_hash = chain[ synced + 1 ]->get_legacy_block_message_hash();
    old->advertise( block_message_type, { legacy_hash } );
    BOOST_REQUIRE( head_reaches( synced + 2 ) );
    BOOST_CHECK_EQUAL( times_requested( *old, legacy_hash ), 1u );
    BOOST_CHECK( head_block_id() == chain[ synced + 1 ]->get_block_id() );

    peer->advertise( block_message_type, { chain[ synced + 2 ]->get_block_id() } );
    BOOST_REQUIRE( head_reaches( synced + 3 ) );
    require_kept( *peer );
    require_kept( *old );
  } );
}

/// D7 (T): once the node's head has not advanced for GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC (60 s), a block id implausibly
/// far past it is no longer ignored: the node restarts sync with the peer that advertised it and asks it for block
/// ids. Before that the same advertisement is ignored. The interval is hard-coded, so the case takes over a minute.
BOOST_AUTO_TEST_CASE( stalled_head_resync_test )
{
  const std::vector< block_ptr > chain = generate_chain( 5 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    // the node saw its head advance at the latest now
    const fc::time_point head_advanced = fc::time_point::now();
    auto peer = make_peer( "peer far ahead" );
    // a head no higher than the node's keeps the restart without any advertisement (stalled_head_restarts_sync_test) out of the way
    peer->hello().last_known_block_number = 5;
    connect_active( *peer );
    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    const block_id_type far_ahead = fake_block_id( 5 + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1, "far ahead" );
    const auto resynced = [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) > id_requests; };

    peer->advertise( block_message_type, { far_ahead } );
    fc::usleep( quiet_period );
    BOOST_REQUIRE( !resynced() );

    // the advertisement is judged when it arrives, so it is repeated until the node acts on it
    const fc::time_point deadline = head_advanced + fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC + 1 + 10 );
    while( !resynced() && fc::time_point::now() < deadline )
    {
      peer->advertise( block_message_type, { far_ahead } );
      wait_until( resynced, fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( resynced(), "the node did not restart sync" );
    const fc::time_point asked = peer->received( fetch_blockchain_item_ids_message_type ).back().time;
    BOOST_CHECK_GE( ( asked - head_advanced ).count(), fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC - 1 ).count() );
    require_kept( *peer );
  } );
}

/// A peer that advertises blocks implausibly far past the node's head, each of a higher number than the last, makes the
/// node ask it for block ids once it advertised GRAPHENE_NET_FAR_AHEAD_ADVERTISEMENTS_BEFORE_RESYNC (3) of them,
/// although the node's head has just advanced; an advertisement repeating a block number doesn't count. The node asks
/// it again no sooner than GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC (30 s) later, however many more it advertises (T)
BOOST_AUTO_TEST_CASE( far_ahead_advertisements_restart_sync_once_per_interval_test )
{
  const uint32_t synced = 5;
  const std::vector< block_ptr > chain = generate_chain( synced );
  start_node();
  run( [&]()
  {
    sync_node( chain, synced );
    auto peer = make_peer( "peer advertising a growing branch" );
    // a head no higher than the node's keeps the restart without any advertisement (stalled_head_restarts_sync_test) out of the way
    peer->hello().last_known_block_number = synced;
    connect_active( *peer );
    BOOST_REQUIRE( wait_until( [&]() { return peer->in_sync(); }, reply_timeout ) );
    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    const auto id_requests_since = [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) - id_requests; };
    uint32_t far_ahead_num = synced + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1;
    const auto advertise_next = [&]() { peer->advertise( block_message_type, { fake_block_id( far_ahead_num++, "growing branch" ) } ); };

    advertise_next();
    peer->advertise( block_message_type, { fake_block_id( far_ahead_num - 1, "growing branch" ) } );
    advertise_next();
    fc::usleep( quiet_period );
    BOOST_REQUIRE_MESSAGE( id_requests_since() == 0, "a repeated block number counted" );

    advertise_next();
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return id_requests_since() != 0; }, reply_timeout ), "the node did not restart sync" );
    const fc::time_point first_restart = peer->received( fetch_blockchain_item_ids_message_type )[ id_requests ].time;

    while( fc::time_point::now() < first_restart + fc::seconds( GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC - 2 ) )
    {
      advertise_next();
      fc::usleep( fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_EQUAL( id_requests_since(), 1u );

    const fc::time_point deadline = first_restart + fc::seconds( GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC + 10 );
    while( id_requests_since() == 1 && fc::time_point::now() < deadline )
    {
      advertise_next();
      wait_until( [&]() { return id_requests_since() > 1; }, fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( id_requests_since() == 2, "the node did not restart sync again" );
    const fc::time_point second_restart = peer->received( fetch_blockchain_item_ids_message_type )[ id_requests + 1 ].time;
    BOOST_CHECK_GE( ( second_restart - first_restart ).count(), fc::seconds( GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC - 1 ).count() );
    require_kept( *peer );
  } );
}

/// A split heals while the node is on the shorter branch with other producers: a sibling peer keeps delivering it the
/// blocks of that branch, so its head keeps advancing by peers' blocks and stall rule 2 doesn't apply. The relay on the
/// longer branch answered the node's only request for block ids with a block the node has, so it offers the node
/// nothing, and advertises the blocks of its branch, each far past the node's head. Those advertisements alone make
/// the node ask the relay for block ids again; it syncs the longer branch from it and switches to it, and its last
/// irreversible block moves onto that branch
BOOST_AUTO_TEST_CASE( far_ahead_restart_moves_producer_to_longer_branch_test )
{
  const uint32_t synced = 26;
  const uint32_t fork_at = 24;
  const uint32_t longer_count = 70;
  const std::vector< block_ptr > shorter = generate_chain( 40 );
  const std::vector< block_ptr > longer = generate_chain( longer_count, fork_at );
  BOOST_REQUIRE( longer[ fork_at - 2 ]->get_block_id() == shorter[ fork_at - 2 ]->get_block_id() );
  BOOST_REQUIRE( longer[ fork_at - 1 ]->get_block_id() != shorter[ fork_at - 1 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( shorter, synced );
    BOOST_REQUIRE_LT( last_irreversible_block_num(), fork_at );
    auto sibling = connect_live_peer( "sibling producer on the shorter branch", shorter );
    auto relay = make_peer( "relay on the longer branch" );
    connect_active( *relay );
    BOOST_REQUIRE( wait_until( [&]() { return relay->in_sync(); }, reply_timeout ) );
    relay->serve_blocks( longer );
    const size_t id_requests = relay->count( fetch_blockchain_item_ids_message_type );
    const auto resynced = [&]() { return relay->count( fetch_blockchain_item_ids_message_type ) > id_requests; };

    uint32_t shorter_head = synced;
    for( int i = 0; i < 10 && !resynced(); ++i )
    {
      sibling->advertise( block_message_type, { shorter[ shorter_head ]->get_block_id() } );
      BOOST_REQUIRE_MESSAGE( head_reaches( ++shorter_head ), "head is " << get_block_num() );
      const uint32_t far_ahead_num = shorter_head + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1 + i;
      BOOST_REQUIRE_LE( far_ahead_num, longer_count );
      relay->advertise( block_message_type, { longer[ far_ahead_num - 1 ]->get_block_id() } );
      wait_until( resynced, fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( resynced(), "the node did not restart sync with the relay" );

    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return head_block_id() == longer.back()->get_block_id(); }, fc::seconds( 30 ) ),
                           "head is " << get_block_num() );
    const uint32_t last_irreversible = last_irreversible_block_num();
    BOOST_CHECK_GE( last_irreversible, fork_at );
    BOOST_CHECK( block_id( last_irreversible ) == longer[ last_irreversible - 1 ]->get_block_id() );
    require_kept( *relay );
  } );
}

/// (T) A lone producer: its head advances only by its own blocks, which don't count as it advancing for stall rule 2.
/// A peer whose head is past the node's but which answered the node's request for block ids with a block the node
/// has advertises nothing; once no peer's block advanced the node's head for GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC
/// (60 s), the node asks it for block ids again, although it produced a block every few seconds, and syncs the blocks
/// past its own from it. (Here the node's own blocks become irreversible at once, so the peer's chain extends them;
/// far_ahead_restart_moves_producer_to_longer_branch_test switches branch.) The interval is hard-coded, so the case
/// takes over a minute
BOOST_AUTO_TEST_CASE( own_blocks_do_not_hold_off_stalled_head_restart_test )
{
  const uint32_t synced = 30;
  const uint32_t count = 60;
  const fc::microseconds production_interval = fc::seconds( 6 );
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node();
  run( [&]()
  {
    sync_node( chain, synced );
    // the node saw a peer's block advance its head at the latest now
    const fc::time_point head_advanced = fc::time_point::now();
    auto ahead = make_peer( "silent peer ahead" );
    ahead->hello().last_known_block_number = count;
    connect_active( *ahead );
    BOOST_REQUIRE( wait_until( [&]() { return ahead->in_sync(); }, reply_timeout ) );
    ahead->serve_blocks( chain );
    const size_t id_requests = ahead->count( fetch_blockchain_item_ids_message_type );
    const auto resynced = [&]() { return ahead->count( fetch_blockchain_item_ids_message_type ) > id_requests; };

    const fc::time_point deadline = head_advanced + fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC + 1 + 15 );
    while( !resynced() && fc::time_point::now() < deadline )
    {
      const uint32_t head = get_block_num();
      schedule_block();
      BOOST_REQUIRE_MESSAGE( head_reaches( head + 1 ), "the node did not produce a block" );
      BOOST_REQUIRE( head_block_id() == chain[ head ]->get_block_id() );
      wait_until( resynced, production_interval );
    }
    BOOST_REQUIRE_MESSAGE( resynced(), "the node did not restart sync" );
    BOOST_REQUIRE_GT( get_block_num(), synced + 5 );
    const fc::time_point asked = ahead->received( fetch_blockchain_item_ids_message_type )[ id_requests ].time;
    BOOST_CHECK_GE( ( asked - head_advanced ).count(), fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC - 1 ).count() );
    BOOST_REQUIRE_MESSAGE( head_reaches( count ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    require_kept( *ahead );
  } );
}

/// (T) A peer that started a sync with the node (it offered blocks the node lacks) and then answers nothing (the node's
/// request timeout is set far past the bound so it keeps the connection) keeps the far-ahead restart off no longer than
/// GRAPHENE_NET_STUCK_SYNC_SEC (30 s): the node asks it for block ids again while it keeps advertising blocks of a
/// growing branch
BOOST_AUTO_TEST_CASE( stuck_sync_does_not_hold_off_far_ahead_restart_test )
{
  const uint32_t synced = 5;
  const std::vector< block_ptr > chain = generate_chain( 10 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( fc::seconds( 120 ).count() ) );
  run( [&]()
  {
    sync_node( chain, synced );
    auto peer = make_peer( "peer that stops answering" );
    peer->serve_blocks( chain );
    peer->ignore( fetch_items_message_type );
    connect_active( *peer );
    BOOST_REQUIRE( peer->wait_for( fetch_items_message_type, reply_timeout ) );
    // the node had the peer's ids, its last progress in this sync, before it asked for a block
    const fc::time_point offered = peer->received( fetch_blockchain_item_ids_message_type ).back().time;
    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    const auto resynced = [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) > id_requests; };

    uint32_t far_ahead_num = synced + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1;
    const fc::time_point deadline = offered + fc::seconds( GRAPHENE_NET_STUCK_SYNC_SEC + 1 + 10 );
    while( !resynced() && fc::time_point::now() < deadline )
    {
      peer->advertise( block_message_type, { fake_block_id( far_ahead_num++, "growing branch" ) } );
      wait_until( resynced, fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( resynced(), "the node did not restart sync" );
    const fc::time_point asked = peer->received( fetch_blockchain_item_ids_message_type )[ id_requests ].time;
    BOOST_CHECK_GE( ( asked - offered ).count(), fc::seconds( GRAPHENE_NET_STUCK_SYNC_SEC - 1 ).count() );
    require_kept( *peer );
  } );
}

/// (T) A peer the node stopped fetching sync blocks from (it answered that it doesn't have a block it offered, while the
/// node thinks it needs the node's blocks) and that advertises blocks of a growing branch is asked for block ids again
/// once its sync made no progress for GRAPHENE_NET_STUCK_SYNC_SEC (30 s), but stays one the node fetches no sync block
/// from, although it now delivers the blocks it offers
BOOST_AUTO_TEST_CASE( far_ahead_restart_keeps_sync_fetching_inhibited_test )
{
  const uint32_t synced = 5;
  const std::vector< block_ptr > chain = generate_chain( 10 );
  start_node();
  run( [&]()
  {
    sync_node( chain, synced );
    std::atomic< bool > delivers = false;
    auto peer = make_peer( "peer missing a block it offered" );
    peer->serve_blocks( chain );
    peer->on( fetch_items_message_type, [&delivers]( test_peer& self, const message& m )
    {
      if( delivers )
      {
        self.answer( m );
        return;
      }
      const fetch_items_message request = m.as< fetch_items_message >();
      for( const item_hash_t& hash : request.items_to_fetch )
        self.send( item_not_available_message( item_id( request.item_type, hash ) ) );
    } );
    connect_active( *peer );
    BOOST_REQUIRE( peer->wait_for( fetch_items_message_type, reply_timeout ) );
    const fc::time_point offered = peer->received( fetch_blockchain_item_ids_message_type ).back().time;
    fc::usleep( quiet_period );
    const size_t block_requests = peer->count( fetch_items_message_type );
    delivers = true;
    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    const auto resynced = [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) > id_requests; };

    uint32_t far_ahead_num = synced + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS + 1;
    const fc::time_point deadline = offered + fc::seconds( GRAPHENE_NET_STUCK_SYNC_SEC + 1 + 10 );
    while( !resynced() && fc::time_point::now() < deadline )
    {
      peer->advertise( block_message_type, { fake_block_id( far_ahead_num++, "growing branch" ) } );
      wait_until( resynced, fc::seconds( 1 ) );
    }
    BOOST_REQUIRE_MESSAGE( resynced(), "the node did not restart sync" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( peer->count( fetch_items_message_type ), block_requests );
    BOOST_CHECK_EQUAL( get_block_num(), synced );
    require_kept( *peer );
  } );
}

/// D7b: every connection the node has was made while its chain was stalled: the write thread is held inside the
/// application of a sync block, with more blocks of the peer that delivered them handed to the chain than it takes at
/// once (maximum_number_of_blocks_to_handle_at_one_time, 4 here), and that peer left. The new peers are asked for
/// blocks the chain then applies from the copies of the peer that left. Once the chain resumes, the node goes on
/// syncing from them at once, although none of them advertises anything.
BOOST_AUTO_TEST_CASE( stall_with_new_connections_test )
{
  const uint32_t count = 30;
  const uint32_t stall_at = 11;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( R"("maximum_blocks_per_peer_during_syncing":5,"maximum_number_of_blocks_to_handle_at_one_time":4)" );
  run( [&]()
  {
    sync_node( chain, stall_at - 1 );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    chain_stall stall( *db, get_chain_plugin(), stall_at );

    auto before = make_peer( "source before the stall" );
    before->serve_blocks( chain );
    connect_active( *before );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
    // it delivers the rest of the chain, which waits for the chain to take more
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *before, chain.back()->get_block_id() ) != 0; }, reply_timeout ) );
    fc::usleep( fc::seconds( 1 ) );
    before->close();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > during;
    for( const char* name : { "source connected during the stall", "second source connected during the stall" } )
    {
      during.push_back( make_peer( name ) );
      during.back()->serve_blocks( chain );
      connect_active( *during.back() );
    }
    BOOST_REQUIRE( wait_until( [&]() { return during.front()->count( fetch_items_message_type ) != 0; }, reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_REQUIRE( stall.holding() );
    stall.open();

    BOOST_REQUIRE_MESSAGE( head_reaches( count ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    for( const auto& peer : during )
      BOOST_CHECK( !peer->closed() );
  } );
}

/// D7c (T): a peer that is ahead of the node but advertises nothing (it answered the node's request for block ids
/// before it had the blocks, and it doesn't advertise to a node it knows to be behind) is asked for block ids again
/// once the node's head has not advanced for GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC (60 s), and the node syncs from
/// it. Once the node caught up, a quiet chain doesn't make it ask again. The interval is hard-coded, so the case
/// takes over two minutes.
BOOST_AUTO_TEST_CASE( stalled_head_restarts_sync_test )
{
  const uint32_t count = 20;
  const uint32_t synced = 10;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node();
  run( [&]()
  {
    sync_node( chain, synced );
    // the node saw its head advance at the latest now
    const fc::time_point head_advanced = fc::time_point::now();
    auto ahead = make_peer( "silent peer ahead" );
    ahead->hello().last_known_block_number = count;
    connect_active( *ahead );
    BOOST_REQUIRE( wait_until( [&]() { return ahead->in_sync(); }, reply_timeout ) );
    ahead->serve_blocks( chain );
    const size_t id_requests = ahead->count( fetch_blockchain_item_ids_message_type );

    BOOST_REQUIRE_MESSAGE( head_reaches( count, fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC + 1 + 10 ) ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    const fc::time_point asked = ahead->received( fetch_blockchain_item_ids_message_type )[ id_requests ].time;
    BOOST_CHECK_GE( ( asked - head_advanced ).count(), fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC - 1 ).count() );

    fc::usleep( quiet_period );
    const size_t id_requests_in_sync = ahead->count( fetch_blockchain_item_ids_message_type );
    fc::usleep( fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC + 5 ) );
    BOOST_CHECK_EQUAL( ahead->count( fetch_blockchain_item_ids_message_type ), id_requests_in_sync );
    require_kept( *ahead );
  } );
}

/// D7d (T): the sync blocks the node stored while its chain was stalled, beyond those it handed to the chain
/// (maximum_number_of_blocks_to_handle_at_one_time, 4 here, as many as one sync request asks for, so the next request's
/// blocks are all stored), are left with no peer's list of ids reaching them when the peer that delivered them leaves.
/// The peer that remains is ahead but advertises nothing; once the node's head has not advanced for
/// GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC (60 s), the node asks it for block ids again, and its reply, whose first id is
/// that of a stored block, has them pushed: none of them is fetched again. The interval is hard-coded, so the case
/// takes over a minute.
BOOST_AUTO_TEST_CASE( stalled_head_restart_pushes_stored_sync_blocks_test )
{
  const uint32_t count = 30;
  const uint32_t stall_at = 11;
  const uint32_t handed_at_once = 4;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( R"("maximum_blocks_per_peer_during_syncing":)" + std::to_string( handed_at_once ) +
              R"(,"maximum_number_of_blocks_to_handle_at_one_time":)" + std::to_string( handed_at_once ) );
  run( [&]()
  {
    sync_node( chain, stall_at - 1 );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    auto ahead = make_peer( "silent peer ahead" );
    ahead->hello().last_known_block_number = count;
    connect_active( *ahead );
    BOOST_REQUIRE( wait_until( [&]() { return ahead->in_sync(); }, reply_timeout ) );

    chain_stall stall( *db, get_chain_plugin(), stall_at );
    auto before = make_peer( "source that leaves" );
    before->serve_blocks( chain );
    connect_active( *before );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *before, chain.back()->get_block_id() ) != 0; }, reply_timeout ) );
    fc::usleep( fc::seconds( 1 ) );
    before->close();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 1; }, reply_timeout ) );
    ahead->serve_blocks( chain );
    const size_t id_requests = ahead->count( fetch_blockchain_item_ids_message_type );
    stall.open();

    const uint32_t applied = stall_at + handed_at_once - 1;
    BOOST_REQUIRE_MESSAGE( head_reaches( applied ), "head is " << get_block_num() );
    fc::usleep( quiet_period );
    BOOST_REQUIRE_EQUAL( get_block_num(), applied );

    BOOST_REQUIRE_MESSAGE( head_reaches( count, fc::seconds( GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC + 1 + 15 ) ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    BOOST_CHECK_GT( ahead->count( fetch_blockchain_item_ids_message_type ), id_requests );
    for( uint32_t num = applied + 1; num <= count; ++num )
      BOOST_CHECK_MESSAGE( times_requested( *ahead, chain[ num - 1 ]->get_block_id() ) == 0, "block " << num << " was fetched again" );
    require_kept( *ahead );
  } );
}

/// D13: a requested block that doesn't link to the node's chain (its parent is missing) restarts sync with the
/// peer that sent it: the node asks it for block ids again and syncs the missing block from it
BOOST_AUTO_TEST_CASE( unlinkable_block_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    auto peer = connect_live_peer( "peer ahead", chain );
    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    // from now on it offers its blocks when asked for ids, so the restarted sync finds the missing one
    peer->serve_blocks( chain );
    peer->advertise( block_message_type, { chain[ 6 ]->get_block_id() } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *peer, chain[ 6 ]->get_block_id() ) != 0; }, reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) > id_requests; }, reply_timeout ) );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    require_kept( *peer );
  } );
}

/// D15: block advertisements are not throttled by the transaction inventory limit. A peer that advertised more
/// transactions than the limit (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * GRAPHENE_NET_MAX_TRX_PER_SECOND * 60)
/// gets the next block it advertises asked for at once: the inventory keeps room for blocks, and the transactions
/// beyond the limit are deferred (see inventory_limit_deferral_test) rather than taking that room. The peer
/// withholds everything it is asked for, so the ignored-request timeout is raised out of the way.
BOOST_AUTO_TEST_CASE( block_advertisements_not_throttled_test )
{
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( fc::seconds( 120 ).count() ), true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    auto flooder = make_peer( "flooding peer" );
    connect_active( *flooder );
    const size_t limit = GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * GRAPHENE_NET_MAX_TRX_PER_SECOND * 60;
    std::vector< item_hash_t > transactions;
    for( size_t i = 0; i < limit + 1000; ++i )
      transactions.push_back( fc::ripemd160::hash( "flooded transaction " + std::to_string( i ) ) );
    flooder->advertise( transactions );
    BOOST_REQUIRE( flooder->wait_for( fetch_items_message_type, reply_timeout ) );

    const block_id_type block = fake_block_id( get_block_num() + 1, "advertised block" );
    flooder->advertise( block_message_type, { block } );
    BOOST_CHECK( wait_until( [&]() { return times_requested( *flooder, block ) != 0; }, reply_timeout ) );
    BOOST_CHECK( !flooder->closed() );
  } );
}

/// D15: a peer advertising as many transaction ids as its inventory takes in a minute
/// (GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER), all sharing their first 8 bytes, doesn't hold up the p2p thread:
/// a block another peer advertises right after is asked for within a block interval.  An inventory message with more
/// ids than that ends the connection (the node no longer lists the peer).  The flooder withholds everything it is asked for, so the ignored-request
/// timeout is raised out of the way.
BOOST_AUTO_TEST_CASE( colliding_transaction_ids_test )
{
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( fc::seconds( 120 ).count() ), true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    const auto colliding_ids = []( uint32_t count )
    {
      std::vector< item_hash_t > ids;
      for( uint32_t n = 0; n < count; ++n )
      {
        item_hash_t id;
        id._hash[ 0 ] = 0x12345678;
        id._hash[ 1 ] = 0x9abcdef0;
        id._hash[ 2 ] = n;
        id._hash[ 3 ] = ~n;
        ids.push_back( id );
      }
      return ids;
    };

    auto flooder = make_peer( "flooding peer" );
    connect_active( *flooder );
    auto block_source = make_peer( "block source" );
    connect_active( *block_source );
    flooder->advertise( colliding_ids( GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER ) );
    const block_id_type block = fake_block_id( get_block_num() + 1, "advertised block" );
    const fc::time_point advertised = fc::time_point::now();
    block_source->advertise( block_message_type, { block } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *block_source, block ) != 0; }, reply_timeout ) );
    const fc::microseconds latency = first_request_time( *block_source, block ) - advertised;
    BOOST_TEST_MESSAGE( "block requested " << latency.count() / 1000 << " ms after it was advertised" );
    BOOST_CHECK_LT( latency.count(), fc::seconds( HIVE_BLOCK_INTERVAL ).count() );
    BOOST_CHECK( flooder->wait_for( fetch_items_message_type, reply_timeout ) );
    BOOST_CHECK( !flooder->closed() );

    // a test_peer's own send queue doesn't take a message that large, so it goes out on a raw connection
    raw_connection oversized( peer_thread );
    oversized.connect_secure( node_endpoint() );
    oversized.handshake( db->get_chain_id() );
    const fc::ip::endpoint oversized_endpoint = oversized.local_endpoint();
    const auto node_lists_oversized = [&]()
    {
      const std::vector< hive::plugins::p2p::api_peer_status > peers = p2p().get_connected_peers();
      return std::any_of( peers.begin(), peers.end(), [&]( const hive::plugins::p2p::api_peer_status& p ) { return p.host == oversized_endpoint; } );
    };
    BOOST_REQUIRE( wait_until( node_lists_oversized, reply_timeout ) );
    oversized.send( item_ids_inventory_message( trx_message_type, colliding_ids( GRAPHENE_NET_MAX_ITEM_IDS_PER_INVENTORY_MESSAGE + 1 ) ) );
    BOOST_CHECK( wait_until( [&]() { return !node_lists_oversized(); }, reply_timeout ) );
    BOOST_CHECK( node_lists( *flooder ) );
  } );
}

/// C3 and relay (category 2): a transaction fetched from peer A is advertised to the in-sync peer B and not
/// back to A; B's fetch is answered from the message cache, an unknown one with item_not_available, and a
/// hash asked for twice in one request is answered once
BOOST_AUTO_TEST_CASE( transaction_relay_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "relayed",
                                                            get_default_expiration() );
    const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
    source->provide( { transaction } );
    source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( hash ); }, reply_timeout ) );
    BOOST_CHECK( !source->was_advertised( hash ) );

    const item_hash_t unknown = fc::ripemd160::hash( std::string( "unknown transaction" ) );
    observer->send( fetch_items_message( trx_message_type, { hash, unknown, hash } ) );
    BOOST_REQUIRE( observer->wait_for( item_not_available_message_type, reply_timeout ) );
    BOOST_REQUIRE( observer->wait_for( trx_message_type, reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( observer->count( trx_message_type ), 1u );
    for( const received_message& r : observer->received( trx_message_type ) )
      BOOST_CHECK( r.msg.as_trx_message().full_transaction->get_transaction_id() == transaction->get_transaction_id() );
    BOOST_CHECK( observer->received_as< item_not_available_message >().front().requested_item.item_hash == unknown );
  } );
}

/// D17: while the pending pool holds more than the fetch gate's threshold the node asks its peers for no more than
/// GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH transactions per GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS, and for
/// blocks as always; so a fast-confirm one peer advertises while another floods it is still fetched and relayed to the
/// peers in sync.  The flooder's own window doesn't bound it: it has delivered small transactions, so one request may
/// ask it for its whole flood, and it delivers each at once, so none stays outstanding.  (One answering that it doesn't
/// have transactions it advertised would be demoted for that, see unavailable_advertised_items_test.)
BOOST_AUTO_TEST_CASE( transaction_fetch_gate_test )
{
  const uint64_t threshold = 2 * 1024;
  const size_t flood_size = 50;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto flooder = make_peer( "flooding peer" );
    connect_active( *flooder );
    auto source = make_peer( "fast-confirm source" );
    connect_active( *source );
    auto block_source = make_peer( "block source" );
    connect_active( *block_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // the flooder delivers small transactions until the node's estimate of its transaction size, followed here,
    // lets one request ask it for the whole flood
    transaction_size_estimate flooder_estimate;
    std::vector< full_transaction_ptr > warm_up;
    while( flooder_estimate.transactions_to_request( 0 ) < flood_size )
    {
      warm_up.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                         "warm-up " + std::to_string( warm_up.size() ), get_default_expiration() ) );
      flooder_estimate.record( warm_up.back()->get_transaction_size() );
    }
    std::vector< item_hash_t > warm_up_hashes;
    for( const full_transaction_ptr& transaction : warm_up )
      warm_up_hashes.push_back( transaction->get_legacy_transaction_message_hash() );
    flooder->provide( warm_up );
    flooder->advertise( warm_up_hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( warm_up_hashes.begin(), warm_up_hashes.end(), [&]( const item_hash_t& hash ) { return observer->was_advertised( hash ); } );
    }, reply_timeout ) );

    // a block would include what takes the pool over the threshold; one that was under way when production stopped
    // can still come, and then the checks are made again
    stop_block_production();
    bool checked_while_gated = false;
    fc::time_point gated_since;
    std::vector< item_hash_t > flood;
    for( int attempt = 0; attempt < 3 && !checked_while_gated; ++attempt )
    {
      const uint32_t head = get_block_num();
      gated_since = fc::time_point::now();
      uint64_t filled = 0;
      for( int i = 0; filled <= threshold; ++i )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            "filler " + std::to_string( attempt ) + "/" + std::to_string( i ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( threshold, head );
      if( get_block_num() != head )
        continue;

      flood.clear();
      std::vector< full_transaction_ptr > flooded_transactions;
      for( size_t i = 0; i < flood_size; ++i )
      {
        flooded_transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                        "flooded " + std::to_string( attempt ) + "/" + std::to_string( i ),
                                                        get_default_expiration() ) );
        flood.push_back( flooded_transactions.back()->get_legacy_transaction_message_hash() );
      }
      flooder->provide( flooded_transactions );
      flooder->advertise( flood );

      witness_block_approve_operation approve;
      approve.witness = HIVE_INIT_MINER_NAME;
      approve.block_id = head_block_id();
      const full_transaction_ptr fast_confirm = build_transaction( approve, get_default_expiration() );
      const item_hash_t hash = fast_confirm->get_legacy_transaction_message_hash();
      source->provide( { fast_confirm } );
      source->advertise( { hash } );
      const block_id_type next_block = fake_block_id( head + 1, "advertised while gated " + std::to_string( attempt ) );
      block_source->advertise( block_message_type, { next_block } );

      const bool fetched = wait_until( [&]()
      {
        return ( source->was_requested( hash ) && times_requested( *block_source, next_block ) != 0 && observer->was_advertised( hash ) &&
                 std::all_of( flood.begin(), flood.end(), [&]( const item_hash_t& flooded ) { return flooder->was_requested( flooded ); } ) ) ||
               get_block_num() != head;
      }, reply_timeout );
      BOOST_REQUIRE( fetched );
      checked_while_gated = get_block_num() == head;
    }
    BOOST_REQUIRE_MESSAGE( checked_while_gated, "a block came before the checks of the gated pool ended, every time" );
    BOOST_REQUIRE_GT( get_chain_plugin().get_published_pending_transactions_size(), threshold );
    // the flood the flooder was asked for while the pool was over the threshold came no more than the minimum per
    // recheck interval (less what delivering a request may have taken), so in at least three passes
    const fc::time_point checked_at = fc::time_point::now();
    std::vector< std::pair< fc::time_point, size_t > > requests;
    for( const received_message& r : flooder->received( fetch_items_message_type ) )
      if( r.time >= gated_since && r.time <= checked_at )
      {
        const fetch_items_message request = r.msg.as< fetch_items_message >();
        BOOST_CHECK_LE( request.items_to_fetch.size(), size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
        const size_t flooded = std::count_if( request.items_to_fetch.begin(), request.items_to_fetch.end(),
                                              [&]( const item_hash_t& item ) { return std::find( flood.begin(), flood.end(), item ) != flood.end(); } );
        if( flooded != 0 )
          requests.emplace_back( r.time, flooded );
      }
    BOOST_REQUIRE( !requests.empty() );
    const fc::microseconds pass_spacing = fc::milliseconds( GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS * 4 / 5 );
    size_t requested_while_gated = 0;
    for( const auto& [ requested_at, requested ] : requests )
    {
      size_t requested_in_pass = 0;
      for( const auto& [ earlier_at, earlier ] : requests )
        if( earlier_at <= requested_at && requested_at - earlier_at < pass_spacing )
          requested_in_pass += earlier;
      BOOST_CHECK_LE( requested_in_pass, size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
      requested_while_gated += requested;
    }
    BOOST_CHECK_EQUAL( requested_while_gated, flood_size );
    BOOST_CHECK_GE( ( requests.back().first - requests.front().first ).count(),
                    pass_spacing.count() * int64_t( ( flood_size - 1 ) / GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
    require_kept( *source );
  } );
}

/// D17: while the gate is closed, a fast-confirm a peer advertises behind a backlog of flooded transactions is in the
/// first request the node sends that peer: the gate's minimum takes the newest candidates first.  The peer withholds
/// the backlog, so a node that took the oldest first (or did not gate) would fill the peer's window with those and
/// never ask for the fast-confirm
BOOST_AUTO_TEST_CASE( fast_confirm_behind_a_backlog_test )
{
  const uint64_t threshold = 2 * 1024;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    // as in transaction_fetch_gate_test, the checks are made again after a block that was under way when production stopped
    stop_block_production();
    bool checked_while_gated = false;
    for( int attempt = 0; attempt < 3 && !checked_while_gated; ++attempt )
    {
      const uint32_t head = get_block_num();
      uint64_t filled = 0;
      for( int i = 0; filled <= threshold; ++i )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            "backlog filler " + std::to_string( attempt ) + "/" + std::to_string( i ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( threshold, head );
      if( get_block_num() != head )
        continue;

      auto relay = make_peer( "relay " + std::to_string( attempt ) );
      connect_active( *relay );
      witness_block_approve_operation approve;
      approve.witness = HIVE_INIT_MINER_NAME;
      approve.block_id = head_block_id();
      const full_transaction_ptr fast_confirm = build_transaction( approve, get_default_expiration() );
      const item_hash_t hash = fast_confirm->get_legacy_transaction_message_hash();
      relay->provide( { fast_confirm } );
      // one inventory: the backlog, then the fast-confirm
      std::vector< item_hash_t > inventory;
      for( int i = 0; i < 200; ++i )
        inventory.push_back( fc::ripemd160::hash( "backlog " + std::to_string( attempt ) + "/" + std::to_string( i ) ) );
      inventory.push_back( hash );
      relay->advertise( inventory );

      BOOST_REQUIRE( wait_until( [&]() { return relay->was_requested( hash ) || get_block_num() != head; }, reply_timeout ) );
      checked_while_gated = get_block_num() == head;
      if( !checked_while_gated )
        continue;
      BOOST_REQUIRE_GT( get_chain_plugin().get_published_pending_transactions_size(), threshold );
      std::vector< fetch_items_message > transaction_requests;
      for( const fetch_items_message& request : relay->received_as< fetch_items_message >() )
        if( request.item_type == trx_message_type )
          transaction_requests.push_back( request );
      BOOST_REQUIRE( !transaction_requests.empty() );
      const std::vector< item_hash_t >& first = transaction_requests.front().items_to_fetch;
      BOOST_CHECK( std::find( first.begin(), first.end(), hash ) != first.end() );
      BOOST_CHECK_LE( first.size(), size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
      require_kept( *relay );
    }
    BOOST_REQUIRE_MESSAGE( checked_while_gated, "a block came before the checks of the gated pool ended, every time" );
  } );
}

/// Not relaying: once the pending pool holds more than the relay limit (with rc-flood-level 0, one full block), a
/// transfer fetched from a peer is accepted into pending but not advertised to the peers in sync, nor fetched again
/// from another peer that advertises it; a feed_publish of the elected witness in the same state is privileged, so it
/// is advertised.  The pool is filled through the API, so the gate is disabled to keep it out of the way.
BOOST_AUTO_TEST_CASE( transactions_past_the_relay_limit_not_relayed_test )
{
  start_node( "", true, { config_line_t( { "rc-flood-level", { "0" } } ),
                          config_line_t( { "p2p-transaction-fetch-gate-threshold", { "0" } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    // a witness's transactions are privileged only once a schedule update (every HIVE_MAX_WITNESSES blocks) elected it
    BOOST_REQUIRE( wait_until( [&]()
    {
      bool elected = false;
      db->with_read_lock( [&]() { elected = db->get_witness( HIVE_INIT_MINER_NAME ).schedule == hive::chain::witness_object::elected; } );
      return elected;
    }, fc::seconds( 2 * HIVE_MAX_WITNESSES * HIVE_BLOCK_INTERVAL ) ) );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto other_source = make_peer( "other source" );
    connect_in_sync( *other_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // as in transaction_fetch_gate_test, the checks are made again after a block that was under way when production stopped
    stop_block_production();
    const std::string padding( HIVE_MAX_MEMO_SIZE - 64, 'x' );
    bool checked_past_the_limit = false;
    for( int attempt = 0; attempt < 3 && !checked_past_the_limit; ++attempt )
    {
      const uint32_t head = get_block_num();
      const uint64_t relay_limit = get_chain_plugin().get_published_relay_limit();
      BOOST_TEST_MESSAGE( "relay limit " << relay_limit << " bytes" );
      for( uint64_t filled = 0; filled <= relay_limit; )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            padding + std::to_string( attempt ) + "/" + std::to_string( filled ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( relay_limit, head );
      if( get_block_num() != head )
        continue;

      const full_transaction_ptr transfer = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            "past the relay limit " + std::to_string( attempt ), get_default_expiration() );
      feed_publish_operation feed;
      feed.publisher = HIVE_INIT_MINER_NAME;
      feed.exchange_rate = price( ASSET( "1.000 TBD" ), ASSET( std::to_string( attempt + 2 ) + ".000 TESTS" ) );
      const full_transaction_ptr privileged = build_transaction( feed, get_default_expiration() );
      const item_hash_t transfer_hash = transfer->get_legacy_transaction_message_hash();
      const item_hash_t privileged_hash = privileged->get_legacy_transaction_message_hash();
      source->provide( { transfer, privileged } );
      source->advertise( { transfer_hash, privileged_hash } );
      BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( privileged_hash ) || get_block_num() != head; }, reply_timeout ) );
      other_source->provide( { transfer } );
      other_source->advertise( { transfer_hash } );
      fc::usleep( quiet_period );
      if( get_block_num() != head )
        continue;
      checked_past_the_limit = true;

      BOOST_CHECK( !observer->was_advertised( transfer_hash ) );
      BOOST_CHECK_EQUAL( times_requested( *source, transfer_hash ), 1u );
      BOOST_CHECK_EQUAL( times_requested( *other_source, transfer_hash ), 0u );
      bool pending = false;
      db->with_read_lock( [&]() { pending = db->is_known_transaction( transfer->get_transaction_id() ); } );
      BOOST_CHECK( pending );
      BOOST_REQUIRE_GT( get_chain_plugin().get_published_pending_transactions_size(), relay_limit );
    }
    BOOST_REQUIRE_MESSAGE( checked_past_the_limit, "a block came before the checks of the full pool ended, every time" );
    require_kept( *source );
    require_kept( *other_source );
  } );
}

/// Held: past the relay limit (rc-flood-level 0) a transfer fetched from a source peer is held, and a peer that
/// advertises it once the node validated it is not asked for it. The node's blocks then take the relayed pending back
/// within the limit while the transfer is still pending, so the node releases it as the blocks drain the relayed
/// pending: it is advertised to the peer that never had it, and neither back to the source nor to the peer that
/// advertised it while it was held. The pool is filled through the API with a block and a half more than the relay
/// limit, so the second block, not the first, brings it back within the limit; the transfer is padded at least as large
/// as the fillers, so no block takes it ahead of them. Blocks are produced only by the case.
BOOST_AUTO_TEST_CASE( released_transaction_not_advertised_back_to_its_advertisers_test )
{
  start_node( "", true, { config_line_t( { "rc-flood-level", { "0" } } ),
                          config_line_t( { "p2p-transaction-fetch-gate-threshold", { "0" } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto late = make_peer( "peer advertising the transfer while it is held" );
    connect_in_sync( *late );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // as in transaction_fetch_gate_test, the pool is filled again after a block that was under way when production stopped
    stop_block_production();
    const std::string padding( HIVE_MAX_MEMO_SIZE - 64, 'x' );
    full_transaction_ptr transfer;
    for( int attempt = 0; attempt < 3 && !transfer; ++attempt )
    {
      const uint32_t head = get_block_num();
      const uint64_t relay_limit = get_chain_plugin().get_published_relay_limit();
      const uint64_t block_size = get_chain_plugin().get_published_maximum_block_size();
      const uint64_t pool = relay_limit + block_size + block_size / 2;
      BOOST_TEST_MESSAGE( "relay limit " << relay_limit << " bytes, pool " << pool << " bytes" );
      for( uint64_t filled = 0; filled <= pool; )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            padding + std::to_string( attempt ) + "/" + std::to_string( filled ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( pool, head );
      if( get_block_num() == head )
        transfer = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                   padding + std::string( 40, 'h' ) + std::to_string( attempt ), get_default_expiration() );
    }
    BOOST_REQUIRE_MESSAGE( transfer, "a block came before the pool was filled, every time" );
    const item_hash_t hash = transfer->get_legacy_transaction_message_hash();

    source->provide( { transfer } );
    source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]()
    {
      bool pending = false;
      db->with_read_lock( [&]() { pending = db->is_known_transaction( transfer->get_transaction_id() ); } );
      return pending;
    }, reply_timeout ) );
    late->provide( { transfer } );
    late->advertise( { hash } );
    fc::usleep( quiet_period );
    BOOST_REQUIRE( !observer->was_advertised( hash ) );
    BOOST_CHECK_EQUAL( times_requested( *late, hash ), 0u );

    const auto included = [&]()
    {
      bool in_block = false;
      db->with_read_lock( [&]() { in_block = db->is_known_transaction( transfer->get_transaction_id(), true ); } );
      return in_block;
    };
    const uint32_t first = get_block_num() + 1;
    for( uint32_t num = first; num < first + 2; ++num )
    {
      fc::usleep( fc::seconds( HIVE_BLOCK_INTERVAL ) );
      schedule_block();
      wait_for_block_num( num );
      BOOST_REQUIRE_MESSAGE( !included(), "block " << num << " included the transfer" );
      if( num == first )
      {
        fc::usleep( quiet_period );
        BOOST_REQUIRE_MESSAGE( !observer->was_advertised( hash ), "the first block already released the transfer" );
      }
    }
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return observer->was_advertised( hash ); }, reply_timeout ), "the transfer was not released" );
    fc::usleep( quiet_period );
    BOOST_CHECK( !source->was_advertised( hash ) );
    BOOST_CHECK( !late->was_advertised( hash ) );
    BOOST_CHECK_EQUAL( times_requested( *source, hash ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *late, hash ), 0u );
    require_kept( *source );
    require_kept( *late );
  } );
}

/// With max-mempool-size 0 a quiet node still relays a burst of many blocks: a transfer fetched from a peer while
/// pending holds all but one block of the relay limit (rc-flood-relay-percent of rc-flood-level + 1 full blocks, about
/// 15 blocks with the defaults) is advertised to the peers in sync.  So neither the relay limit nor anything else that
/// keeps a transaction from being fetched or relayed engages below the relay limit because of max-mempool-size.  The
/// pool is filled through the API; there is no fetch gate by default.
BOOST_AUTO_TEST_CASE( burst_relayed_with_max_mempool_size_0_test )
{
  start_node( "", true, { config_line_t( { "max-mempool-size", { "0" } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // as in transaction_fetch_gate_test, the checks are made again after a block that was under way when production stopped
    stop_block_production();
    const std::string padding( HIVE_MAX_MEMO_SIZE - 64, 'x' );
    bool checked_with_the_burst = false;
    for( int attempt = 0; attempt < 3 && !checked_with_the_burst; ++attempt )
    {
      const uint32_t head = get_block_num();
      const uint64_t block_size = get_chain_plugin().get_published_maximum_block_size();
      const uint64_t burst = get_chain_plugin().get_published_relay_limit() - block_size;
      BOOST_TEST_MESSAGE( "burst " << burst << " bytes" );
      BOOST_REQUIRE_GT( burst, 10 * block_size );
      for( uint64_t filled = 0; filled <= burst; )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            padding + std::to_string( attempt ) + "/" + std::to_string( filled ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( burst, head );
      if( get_block_num() != head )
        continue;

      const full_transaction_ptr transfer = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            "behind a burst " + std::to_string( attempt ), get_default_expiration() );
      const item_hash_t transfer_hash = transfer->get_legacy_transaction_message_hash();
      source->provide( { transfer } );
      source->advertise( { transfer_hash } );
      const bool advertised = wait_until( [&]() { return observer->was_advertised( transfer_hash ) || get_block_num() != head; }, reply_timeout );
      if( get_block_num() != head )
        continue;
      checked_with_the_burst = true;

      BOOST_CHECK( advertised );
      BOOST_CHECK( observer->was_advertised( transfer_hash ) );
      BOOST_CHECK_GT( get_chain_plugin().get_published_pending_transactions_size(), burst );
    }
    BOOST_REQUIRE_MESSAGE( checked_with_the_burst, "a block came before the checks of the burst ended, every time" );
    require_kept( *source );
  } );
}

/// Without p2p-transaction-fetch-gate-threshold the node has no fetch gate: while the pending pool holds twice what a
/// threshold derived from the relay limit would be (twice the relay limit, and at least one block above it), several
/// peers that advertise transactions at once are each asked for all of them in their first request, more in all than
/// the gated minimum.  A closed gate would share that minimum among them, so some would be asked for fewer.  The pool
/// is filled through the API.
BOOST_AUTO_TEST_CASE( no_fetch_gate_by_default_test )
{
  const size_t peer_count = 6;
  start_node( "", true, { config_line_t( { "rc-flood-level", { "0" } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::vector< std::unique_ptr< test_peer > > peers;
    for( size_t i = 0; i < peer_count; ++i )
    {
      peers.push_back( make_peer( "offering peer " + std::to_string( i ) ) );
      connect_active( *peers.back() );
    }
    // what one request may ask a peer that delivered no transaction yet for
    const size_t window = transaction_size_estimate().transactions_to_request( 0 );
    BOOST_REQUIRE_GT( peer_count * window, size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );

    // as in transaction_fetch_gate_test, the checks are made again after a block that was under way when production stopped
    stop_block_production();
    const std::string padding( HIVE_MAX_MEMO_SIZE - 64, 'x' );
    bool checked_with_the_pool = false;
    for( int attempt = 0; attempt < 3 && !checked_with_the_pool; ++attempt )
    {
      const uint32_t head = get_block_num();
      const uint64_t relay_limit = get_chain_plugin().get_published_relay_limit();
      const uint64_t derived_threshold = std::max( 2 * relay_limit, relay_limit + get_chain_plugin().get_published_maximum_block_size() );
      const uint64_t pool = 2 * derived_threshold;
      BOOST_TEST_MESSAGE( "relay limit " << relay_limit << " bytes, pool " << pool << " bytes" );
      for( uint64_t filled = 0; filled <= pool; )
      {
        const full_transaction_ptr filler = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                            padding + std::to_string( attempt ) + "/" + std::to_string( filled ),
                                                            get_default_expiration() );
        schedule_transaction( filler );
        filled += filler->get_transaction_size();
      }
      wait_for_pool_over( pool, head );
      if( get_block_num() != head )
        continue;

      std::vector< std::vector< item_hash_t > > offers;
      for( size_t i = 0; i < peer_count; ++i )
      {
        const std::vector< full_transaction_ptr > offer = transfers( "offered " + std::to_string( attempt ) + "/" + std::to_string( i ), window );
        peers[ i ]->provide( offer );
        offers.push_back( hashes_of( offer ) );
      }
      const fc::time_point advertised_at = fc::time_point::now();
      for( size_t i = 0; i < peer_count; ++i )
        peers[ i ]->advertise( offers[ i ] );
      const bool requested = wait_until( [&]()
      {
        for( size_t i = 0; i < peer_count; ++i )
          for( const item_hash_t& hash : offers[ i ] )
            if( !peers[ i ]->was_requested( hash ) )
              return get_block_num() != head;
        return true;
      }, reply_timeout );
      if( get_block_num() != head )
        continue;
      checked_with_the_pool = true;

      BOOST_REQUIRE( requested );
      BOOST_REQUIRE_GT( get_chain_plugin().get_published_pending_transactions_size(), derived_threshold );
      for( size_t i = 0; i < peer_count; ++i )
      {
        BOOST_TEST_CONTEXT( "peer " << i )
        {
          std::optional< fetch_items_message > first;
          for( const received_message& r : peers[ i ]->received( fetch_items_message_type ) )
            if( r.time >= advertised_at && !first )
            {
              const fetch_items_message request = r.msg.as< fetch_items_message >();
              if( request.item_type == trx_message_type )
                first = request;
            }
          BOOST_REQUIRE( first );
          BOOST_CHECK_EQUAL( first->items_to_fetch.size(), window );
        }
      }
      size_t requested_from_all = 0;
      for( const auto& peer : peers )
        requested_from_all += transactions_requested( *peer, advertised_at );
      BOOST_CHECK_EQUAL( requested_from_all, peer_count * window );
    }
    BOOST_REQUIRE_MESSAGE( checked_with_the_pool, "a block came before the checks of the full pool ended, every time" );
    for( const auto& peer : peers )
      require_kept( *peer );
  } );
}

/// A fast-confirm the node accepts is advertised to the peers in sync; another one for the same block, which the node
/// ignores (it already has one at least as new from that witness), is not, nor fetched again from another peer
BOOST_AUTO_TEST_CASE( ignored_fast_confirm_not_relayed_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto other_source = make_peer( "other source" );
    connect_in_sync( *other_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    witness_block_approve_operation approve;
    approve.witness = HIVE_INIT_MINER_NAME;
    approve.block_id = head_block_id();
    const full_transaction_ptr accepted = build_transaction( approve, get_default_expiration() );
    const full_transaction_ptr ignored = build_transaction( approve, get_default_expiration() - 1 );
    const item_hash_t accepted_hash = accepted->get_legacy_transaction_message_hash();
    const item_hash_t ignored_hash = ignored->get_legacy_transaction_message_hash();

    source->provide( { accepted } );
    source->advertise( { accepted_hash } );
    BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( accepted_hash ); }, reply_timeout ) );

    source->provide( { ignored } );
    source->advertise( { ignored_hash } );
    BOOST_REQUIRE( wait_until( [&]() { return source->was_requested( ignored_hash ); }, reply_timeout ) );
    other_source->provide( { ignored } );
    other_source->advertise( { ignored_hash } );
    fc::usleep( quiet_period );
    BOOST_CHECK( !observer->was_advertised( ignored_hash ) );
    BOOST_CHECK_EQUAL( times_requested( *source, ignored_hash ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *other_source, ignored_hash ), 0u );
    require_kept( *source );
  } );
}

/// A fast-confirm with two signatures, one with two operations, and one of more than max_fast_confirm_transaction_size
/// packed bytes (a long encoding of its empty extensions, part of its message hash) are refused before any key is
/// recovered from them: none is advertised, each is recorded as failed (another peer advertising it is not asked for
/// it), and the peer that delivered them is kept
BOOST_AUTO_TEST_CASE( malformed_fast_confirm_refused_before_key_recovery_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto other_source = make_peer( "other source" );
    connect_in_sync( *other_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    witness_block_approve_operation approve;
    approve.witness = HIVE_INIT_MINER_NAME;
    approve.block_id = head_block_id();
    const auto approval = [&]( size_t operations, const std::vector< fc::ecc::private_key >& keys, size_t expiration )
    {
      signed_transaction tx;
      db->with_read_lock( [&]()
      {
        tx.set_expiration( db->head_block_time() + expiration );
        tx.set_reference_block( db->head_block_id() );
      } );
      for( size_t i = 0; i < operations; ++i )
        tx.operations.emplace_back( approve );
      const full_transaction_ptr transaction =
        hive::chain::full_transaction_type::create_from_signed_transaction( tx, hive::protocol::pack_type::hf26, false );
      transaction->sign_transaction( keys, db->get_chain_id(), hive::protocol::pack_type::hf26 );
      return transaction;
    };
    const fc::ecc::private_key second_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "second signer" ) ) );
    const full_transaction_ptr two_signatures = approval( 1, { init_account_priv_key, second_key }, get_default_expiration() );
    const full_transaction_ptr two_operations = approval( 2, { init_account_priv_key }, get_default_expiration() - 1 );
    const full_transaction_ptr well_formed = approval( 1, { init_account_priv_key }, get_default_expiration() - 2 );
    // the empty extensions set, encoded last before the signatures, rewritten as that many void_t entries
    const hive::chain::serialized_transaction_data& serialized = well_formed->get_serialized_transaction();
    BOOST_REQUIRE_EQUAL( *( serialized.transaction_end - 1 ), 0 );
    std::vector< char > long_extensions( serialized.begin, serialized.transaction_end - 1 );
    const uint32_t extension_count = hive::chain::max_fast_confirm_transaction_size;
    {
      std::vector< char > count = fc::raw::pack_to_vector( fc::unsigned_int( extension_count ) );
      long_extensions.insert( long_extensions.end(), count.begin(), count.end() );
    }
    long_extensions.insert( long_extensions.end(), extension_count, 0 );
    long_extensions.insert( long_extensions.end(), serialized.transaction_end, serialized.signed_transaction_end );
    const full_transaction_ptr oversized =
      hive::chain::full_transaction_type::create_from_serialized_transaction( long_extensions.data(), long_extensions.size(), false );
    BOOST_REQUIRE_GT( oversized->get_transaction_size(), hive::chain::max_fast_confirm_transaction_size );
    BOOST_REQUIRE_EQUAL( oversized->get_transaction().operations.size(), 1u );
    BOOST_REQUIRE_EQUAL( oversized->get_transaction().signatures.size(), 1u );
    const std::vector< item_hash_t > hashes{ two_signatures->get_legacy_transaction_message_hash(),
                                             two_operations->get_legacy_transaction_message_hash(),
                                             oversized->get_legacy_transaction_message_hash() };

    source->provide( { two_signatures, two_operations } );
    source->provide_raw( hashes.back(), long_extensions );
    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();
    source->advertise( hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( hashes.begin(), hashes.end(), [&]( const item_hash_t& hash ) { return source->was_requested( hash ); } );
    }, reply_timeout ) );
    fc::usleep( quiet_period );
    other_source->provide( { two_signatures, two_operations } );
    other_source->provide_raw( hashes.back(), long_extensions );
    other_source->advertise( hashes );
    fc::usleep( quiet_period );

    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );
    for( const item_hash_t& hash : hashes )
    {
      BOOST_CHECK( !observer->was_advertised( hash ) );
      BOOST_CHECK_EQUAL( times_requested( *source, hash ), 1u );
      BOOST_CHECK_EQUAL( times_requested( *other_source, hash ), 0u );
    }
    require_kept( *source );
    BOOST_CHECK( node_lists( *source ) );
  } );
}

/// A trx_message carrying a well-formed fast-confirm followed by padding has the message hash of that fast-confirm,
/// which covers only the transaction's bytes.  Its first advertiser sends the padded copy, its second the genuine one:
/// the approval is recorded and relayed, and what the node sends on is the transaction alone, without the padding
BOOST_AUTO_TEST_CASE( padded_fast_confirm_taken_as_the_approval_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto other_source = make_peer( "other source" );
    connect_in_sync( *other_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    witness_block_approve_operation ahead;
    ahead.witness = HIVE_INIT_MINER_NAME;
    ahead.block_id = fake_block_id( get_block_num() + 2, "padded approval" );
    const full_transaction_ptr genuine = build_transaction( ahead, get_default_expiration() );
    const hive::chain::serialized_transaction_data& serialized = genuine->get_serialized_transaction();
    std::vector< char > padded( serialized.begin, serialized.signed_transaction_end );
    padded.resize( hive::chain::max_fast_confirm_transaction_size + 1 );
    const item_hash_t hash = genuine->get_legacy_transaction_message_hash();

    source->provide_raw( hash, padded );
    other_source->provide( { genuine } );
    source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return source->was_requested( hash ); }, reply_timeout ) );
    other_source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( hash ); }, reply_timeout ) );

    observer->send( fetch_items_message( trx_message_type, { hash } ) );
    BOOST_REQUIRE( observer->wait_for( trx_message_type, reply_timeout ) );
    const message relayed = observer->received( trx_message_type ).back().msg;
    BOOST_CHECK_EQUAL( relayed.data.size(), genuine->get_transaction_size() );
    BOOST_CHECK( relayed.as_trx_message().full_transaction->get_transaction_id() == genuine->get_transaction_id() );
    require_kept( *source );
    require_kept( *other_source );
  } );
}

/// Behind a relay, a fast-confirm from a witness off the schedule is ignored without any key recovered from it and is
/// not advertised; one from the scheduled witness for a block a few above the head, which the node doesn't hold yet,
/// is recorded and advertised
BOOST_AUTO_TEST_CASE( fast_confirm_relayed_only_if_it_can_change_something_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    witness_block_approve_operation unscheduled;
    unscheduled.witness = "nobody";
    unscheduled.block_id = head_block_id();
    const full_transaction_ptr ignored = build_transaction( unscheduled, get_default_expiration() );
    const item_hash_t ignored_hash = ignored->get_legacy_transaction_message_hash();
    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();
    source->provide( { ignored } );
    source->advertise( { ignored_hash } );
    BOOST_REQUIRE( wait_until( [&]() { return source->was_requested( ignored_hash ); }, reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );
    BOOST_CHECK( !observer->was_advertised( ignored_hash ) );

    witness_block_approve_operation ahead;
    ahead.witness = HIVE_INIT_MINER_NAME;
    ahead.block_id = fake_block_id( get_block_num() + 2, "not arrived yet" );
    const full_transaction_ptr accepted = build_transaction( ahead, get_default_expiration() );
    const item_hash_t accepted_hash = accepted->get_legacy_transaction_message_hash();
    source->provide( { accepted } );
    source->advertise( { accepted_hash } );
    BOOST_CHECK( wait_until( [&]() { return observer->was_advertised( accepted_hash ); }, reply_timeout ) );
    require_kept( *source );
  } );
}

/// The broadcast API refuses a fast-confirm with two signatures before any key is recovered from it (by the worker
/// threads or by validation), with an exception that doesn't carry the transaction
BOOST_AUTO_TEST_CASE( malformed_fast_confirm_refused_at_the_api_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    witness_block_approve_operation approve;
    approve.witness = HIVE_INIT_MINER_NAME;
    approve.block_id = head_block_id();
    signed_transaction unsigned_tx;
    db->with_read_lock( [&]()
    {
      unsigned_tx.set_expiration( db->head_block_time() + get_default_expiration() );
      unsigned_tx.set_reference_block( db->head_block_id() );
    } );
    unsigned_tx.operations.emplace_back( approve );
    const full_transaction_ptr signed_twice =
      hive::chain::full_transaction_type::create_from_signed_transaction( unsigned_tx, hive::protocol::pack_type::hf26, false );
    const fc::ecc::private_key second_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "second signer" ) ) );
    signed_twice->sign_transaction( { init_account_priv_key, second_key }, db->get_chain_id(), hive::protocol::pack_type::hf26 );
    const signed_transaction tx = signed_twice->get_transaction();
    BOOST_REQUIRE_EQUAL( tx.signatures.size(), 2u );

    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();
    bool thrown = false;
    try
    {
      full_transaction_ptr result;
      get_chain_plugin().determine_encoding_and_accept_transaction( result, tx, []( bool ) {},
                                                                    hive::plugins::chain::chain_plugin::lock_type::fc );
    }
    catch( const fc::exception& e )
    {
      thrown = true;
      const std::string signature = fc::json::to_string( fc::variant( tx.signatures.front() ) );
      BOOST_CHECK( e.to_detail_string().find( signature.substr( 1, signature.size() - 2 ) ) == std::string::npos );
    }
    BOOST_CHECK( thrown );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );
  } );
}

/// The broadcast API refuses a transaction larger than maximum_block_size - 256 as too large before the worker threads
/// get it (no key is recovered from it), and passes one of exactly that size on to them
BOOST_AUTO_TEST_CASE( oversized_transaction_refused_at_the_api_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    const uint32_t maximum_block_size = get_chain_plugin().get_published_maximum_block_size();
    BOOST_REQUIRE_GT( maximum_block_size, 256u );
    const size_t limit = maximum_block_size - 256;

    // signed, with a custom_json whose json is a string padded so the transaction has @p size bytes
    const auto of_size = [&]( size_t size, const std::string& id )
    {
      custom_json_operation op;
      op.required_posting_auths.insert( HIVE_INIT_MINER_NAME );
      op.id = id;
      size_t padding = size;
      for( int attempt = 0; attempt < 4; ++attempt )
      {
        op.json = "\"" + std::string( padding, 'a' ) + "\"";
        const full_transaction_ptr built = build_transaction( op, get_default_expiration() );
        if( built->get_transaction_size() == size )
          return built->get_transaction();
        padding = padding + size - built->get_transaction_size();
      }
      BOOST_FAIL( "could not build a transaction of " << size << " bytes" );
      return signed_transaction();
    };
    const auto broadcast = [&]( const signed_transaction& tx )
    {
      full_transaction_ptr result;
      get_chain_plugin().determine_encoding_and_accept_transaction( result, tx, []( bool ) {},
                                                                    hive::plugins::chain::chain_plugin::lock_type::fc );
    };

    const signed_transaction oversized = of_size( limit + 1, "oversized" );
    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();
    bool thrown = false;
    try
    {
      broadcast( oversized );
    }
    catch( const fc::assert_exception& e )
    {
      thrown = true;
      BOOST_CHECK_MESSAGE( e.to_detail_string().find( "Transaction too large" ) != std::string::npos, e.to_detail_string() );
    }
    BOOST_CHECK( thrown );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );

    // what the chain then makes of it (resource credits for its size, say) is not the size check's
    std::optional< std::string > at_limit_error;
    try
    {
      broadcast( of_size( limit, "at the limit" ) );
    }
    catch( const fc::exception& e )
    {
      at_limit_error = e.to_detail_string();
    }
    BOOST_CHECK_MESSAGE( !at_limit_error || at_limit_error->find( "Transaction too large" ) == std::string::npos,
                         at_limit_error.value_or( "" ) );
    BOOST_CHECK( wait_until( [&]()
    {
      return hive::chain::full_transaction_type::get_number_of_signatures_recovered() > recovered_before;
    }, reply_timeout ) );
  } );
}

/// The broadcast API refuses a fast-confirm the chain does not record, as a peer's would be ignored: one from a witness
/// off the schedule and one with a signature that isn't the witness's, as 1.28.9 did, and one correctly signed that is
/// not newer than the one recorded for its witness. None is advertised. A valid one is accepted and advertised to the
/// peers in sync
BOOST_AUTO_TEST_CASE( unrecorded_fast_confirm_refused_at_the_api_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // as network_broadcast_api's broadcast_transaction does
    const auto broadcast = [&]( const full_transaction_ptr& transaction )
    {
      const signed_transaction tx = transaction->get_transaction();
      full_transaction_ptr result;
      get_chain_plugin().determine_encoding_and_accept_transaction( result, tx, []( bool ) {},
                                                                    hive::plugins::chain::chain_plugin::lock_type::fc );
      p2p().broadcast_transaction( result );
    };
    uint32_t built = 0; // each one expires a second before the one built before it, so they differ
    const auto signed_by = [&]( const witness_block_approve_operation& approve, const fc::ecc::private_key& key )
    {
      signed_transaction unsigned_tx;
      db->with_read_lock( [&]()
      {
        unsigned_tx.set_expiration( db->head_block_time() + get_default_expiration() - built++ );
        unsigned_tx.set_reference_block( db->head_block_id() );
      } );
      unsigned_tx.operations.emplace_back( approve );
      const full_transaction_ptr transaction =
        hive::chain::full_transaction_type::create_from_signed_transaction( unsigned_tx, hive::protocol::pack_type::hf26, false );
      transaction->sign_transaction( { key }, db->get_chain_id(), hive::protocol::pack_type::hf26 );
      return transaction;
    };

    witness_block_approve_operation unscheduled;
    unscheduled.witness = "nobody";
    unscheduled.block_id = head_block_id();
    const full_transaction_ptr off_schedule = signed_by( unscheduled, init_account_priv_key );
    BOOST_CHECK_THROW( broadcast( off_schedule ), fc::exception );

    witness_block_approve_operation ahead;
    ahead.witness = HIVE_INIT_MINER_NAME;
    ahead.block_id = fake_block_id( get_block_num() + 2, "approved through the api" );
    const fc::ecc::private_key other_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "not the witness" ) ) );
    const full_transaction_ptr wrong_signature = signed_by( ahead, other_key );
    BOOST_CHECK_THROW( broadcast( wrong_signature ), fc::exception );

    const full_transaction_ptr valid = signed_by( ahead, init_account_priv_key );
    broadcast( valid );
    BOOST_CHECK( wait_until( [&]() { return observer->was_advertised( valid->get_legacy_transaction_message_hash() ); }, reply_timeout ) );

    const full_transaction_ptr not_newer = signed_by( ahead, init_account_priv_key );
    BOOST_CHECK_THROW( broadcast( not_newer ), fc::exception );
    fc::usleep( quiet_period );
    BOOST_CHECK( !observer->was_advertised( off_schedule->get_legacy_transaction_message_hash() ) );
    BOOST_CHECK( !observer->was_advertised( wrong_signature->get_legacy_transaction_message_hash() ) );
    BOOST_CHECK( !observer->was_advertised( not_newer->get_legacy_transaction_message_hash() ) );
    require_kept( *observer );
  } );
}

/// A fast-confirm the chain ignores (not newer than the one recorded for its witness) is checked in full, so a wrong
/// signature is reported, only when it was submitted through the API (transaction_flow_control::set_submitted_by_api()),
/// whatever its sender; one handed over with an empty sender, as with any other, is ignored without that check
BOOST_AUTO_TEST_CASE( ignored_fast_confirm_checked_only_when_submitted_by_api_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    witness_block_approve_operation ahead;
    ahead.witness = HIVE_INIT_MINER_NAME;
    ahead.block_id = fake_block_id( get_block_num() + 2, "approval recorded first" );
    const fc::ecc::private_key other_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "not the witness" ) ) );
    write_order order;
    // each one expires a second before the one queued before it, so they differ
    const auto signed_by = [&]( const fc::ecc::private_key& key )
    {
      signed_transaction unsigned_tx;
      db->with_read_lock( [&]()
      {
        unsigned_tx.set_expiration( db->head_block_time() + get_default_expiration() - order.size() );
        unsigned_tx.set_reference_block( db->head_block_id() );
      } );
      unsigned_tx.operations.emplace_back( ahead );
      const full_transaction_ptr transaction =
        hive::chain::full_transaction_type::create_from_signed_transaction( unsigned_tx, hive::protocol::pack_type::hf26, false );
      transaction->sign_transaction( { key }, db->get_chain_id(), hive::protocol::pack_type::hf26 );
      return transaction;
    };
    const auto queued = [&]( const fc::ecc::private_key& key, const std::string& sender, bool by_api, const std::string& label )
    {
      auto transaction = std::make_shared< recorded_transaction >( signed_by( key ), sender, label, order );
      if( by_api )
        transaction->set_submitted_by_api();
      const size_t served = order.size();
      get_chain_plugin().queue_transaction( transaction );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return order.size() > served; }, reply_timeout ), label << " was not served" );
      return transaction;
    };

    const auto recorded = queued( init_account_priv_key, "", true, "recorded" );
    BOOST_REQUIRE( !recorded->get_exception() );
    BOOST_REQUIRE( !recorded->was_ignored() );

    for( const std::string& sender : { std::string(), std::string( "peer key" ) } )
    {
      BOOST_TEST_CONTEXT( "sender '" << sender << "'" )
      {
        const auto from_peer = queued( other_key, sender, false, "from a peer, sender '" + sender + "'" );
        BOOST_CHECK( from_peer->was_ignored() );
        BOOST_CHECK( !from_peer->get_exception() );
        const auto by_api = queued( other_key, sender, true, "through the api, sender '" + sender + "'" );
        BOOST_CHECK( by_api->was_ignored() );
        BOOST_CHECK( by_api->get_exception() );
      }
    }
  } );
}

/// The chain's writer serves the blocks first, then the fast-confirms, then the other transactions, each in the order
/// they were queued.  With the writer held inside a block: transfers, then a block, then more fast-confirms from one sender
/// than its lane takes, then one from another sender.  The block is served first, the second sender's fast-confirm before
/// the transfers and before the first sender's last ones, which took the ordinary queue
BOOST_AUTO_TEST_CASE( fast_confirms_served_before_other_transactions_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    const size_t transfer_count = 5;
    // more than the lane holds for one sender (two blocks' worth from every witness)
    const size_t flooding_count = 4 * HIVE_MAX_WITNESSES;
    const std::vector< full_transaction_ptr > transfers_queued = transfers( "queued before the fast-confirms", transfer_count );
    witness_block_approve_operation approve;
    approve.witness = HIVE_INIT_MINER_NAME;
    approve.block_id = head_block_id();
    std::vector< full_transaction_ptr > flooding;
    for( size_t i = 0; i < flooding_count; ++i )
      flooding.push_back( build_transaction( approve, get_default_expiration() - i ) );
    const full_transaction_ptr other = build_transaction( approve, get_default_expiration() - flooding_count );
    fc::time_point_sec block_time;
    hive::protocol::account_name_type block_witness;
    const uint32_t stall_at = get_block_num() + 1;
    db->with_read_lock( [&]()
    {
      block_time = db->get_slot_time( 2 );
      block_witness = db->get_scheduled_witness( 2 );
    } );

    write_order order;
    {
      chain_stall stall( *db, get_chain_plugin(), stall_at );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
      for( size_t i = 0; i < transfer_count; ++i )
        get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( transfers_queued[ i ], "", "t" + std::to_string( i ), order ) );
      get_chain_plugin().queue_generate_block_request( std::make_shared< recorded_block_request >( block_time, block_witness, init_account_priv_key, order ) );
      for( size_t i = 0; i < flooding_count; ++i )
        get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( flooding[ i ], "flooding sender", "x" + std::to_string( i ), order ) );
      get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( other, "other sender", "y", order ) );
      fc::usleep( fc::milliseconds( 200 ) );
      BOOST_REQUIRE_EQUAL( order.size(), 0u );
    }
    BOOST_REQUIRE( wait_until( [&]() { return order.size() == transfer_count + flooding_count + 2; }, reply_timeout ) );

    BOOST_CHECK_EQUAL( order.position( "block" ), 0u );
    BOOST_CHECK_LT( order.position( "x0" ), order.position( "t0" ) );
    BOOST_CHECK_LT( order.position( "y" ), order.position( "t0" ) );
    BOOST_CHECK_LT( order.position( "y" ), order.position( "x" + std::to_string( flooding_count - 1 ) ) );
    for( size_t i = 1; i < transfer_count; ++i )
      BOOST_CHECK_LT( order.position( "t" + std::to_string( i - 1 ) ), order.position( "t" + std::to_string( i ) ) );
    for( size_t i = 1; i < flooding_count; ++i )
      BOOST_CHECK_LT( order.position( "x" + std::to_string( i - 1 ) ), order.position( "x" + std::to_string( i ) ) );
  } );
}

/// One sender's fast-confirms are served in the order they were queued, also when its lane drains while some of them
/// wait in the ordinary queue: with the writer held, as many as its lane takes and one more, which takes the ordinary
/// queue behind a transfer; when the last one of the lane is served, the sender's next one is queued.  It is served after
/// the one in the ordinary queue, not in the emptied lane before it
BOOST_AUTO_TEST_CASE( fast_confirms_of_one_sender_served_in_order_past_the_lane_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    // as many as the lane holds for one sender (two blocks' worth from every witness)
    const size_t lane_count = 2 * HIVE_MAX_WITNESSES;
    const std::vector< full_transaction_ptr > transfers_queued = transfers( "queued before the overflow", 1 );
    witness_block_approve_operation approve;
    approve.witness = HIVE_INIT_MINER_NAME;
    approve.block_id = head_block_id();
    std::vector< full_transaction_ptr > approvals;
    for( size_t i = 0; i < lane_count + 2; ++i )
      approvals.push_back( build_transaction( approve, get_default_expiration() - i ) );
    const std::string sender = "relaying sender";
    const std::string overflowed = "x" + std::to_string( lane_count );
    const std::string queued_later = "x" + std::to_string( lane_count + 1 );
    const uint32_t stall_at = get_block_num() + 1;

    write_order order;
    // queues the sender's next fast-confirm once it is served, so from the writer, while the next one is taken
    class queueing_next : public recorded_transaction
    {
    public:
      queueing_next( const full_transaction_ptr& transaction, const std::string& sender, const std::string& label, write_order& order,
                     hive::plugins::chain::chain_plugin& chain, std::shared_ptr< recorded_transaction > next )
        : recorded_transaction( transaction, sender, label, order ), _chain( chain ), _next( std::move( next ) ) {}

      void on_worker_done( appbase::application& app ) const override
      {
        recorded_transaction::on_worker_done( app );
        _chain.queue_transaction( _next );
      }

    private:
      hive::plugins::chain::chain_plugin& _chain;
      const std::shared_ptr< recorded_transaction > _next;
    };
    {
      chain_stall stall( *db, get_chain_plugin(), stall_at );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
      for( size_t i = 0; i + 1 < lane_count; ++i )
        get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( approvals[ i ], sender, "x" + std::to_string( i ), order ) );
      get_chain_plugin().queue_transaction( std::make_shared< queueing_next >( approvals[ lane_count - 1 ], sender, "x" + std::to_string( lane_count - 1 ), order,
        get_chain_plugin(), std::make_shared< recorded_transaction >( approvals[ lane_count + 1 ], sender, queued_later, order ) ) );
      get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( transfers_queued[ 0 ], "", "t0", order ) );
      get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( approvals[ lane_count ], sender, overflowed, order ) );
      fc::usleep( fc::milliseconds( 200 ) );
      BOOST_REQUIRE_EQUAL( order.size(), 0u );
    }
    BOOST_REQUIRE( wait_until( [&]() { return order.size() == lane_count + 3; }, reply_timeout ) );

    BOOST_CHECK_LT( order.position( "x" + std::to_string( lane_count - 1 ) ), order.position( "t0" ) );
    BOOST_CHECK_LT( order.position( "t0" ), order.position( overflowed ) );
    BOOST_CHECK_LT( order.position( overflowed ), order.position( queued_later ) );
    for( size_t i = 1; i < lane_count; ++i )
      BOOST_CHECK_LT( order.position( "x" + std::to_string( i - 1 ) ), order.position( "x" + std::to_string( i ) ) );
  } );
}

namespace
{
  /// records @p label in a write_order when the chain ignores a fast-confirm of @p witness, who is not on the schedule
  class ignored_fast_confirm_recorder : public fc::appender
  {
  public:
    ignored_fast_confirm_recorder( const std::string& witness, const std::string& label, write_order& order )
      : _witness( witness ), _label( label ), _order( order ) {}

    void log( const fc::log_message& m ) override
    {
      if( m.get_format().find( "who is not on the schedule" ) == std::string::npos )
        return;
      const fc::variant_object data = m.get_data();
      const auto witness = data.find( "witness" );
      if( witness != data.end() && witness->value().as_string() == _witness )
        _order.record( _label );
    }

  private:
    const std::string _witness;
    const std::string _label;
    write_order& _order;
  };
}

/// A peer's fast-confirms count against its room in the chain's fast-confirm lane by the key its hello proved, not by
/// the node id it names.  With the writer held inside a block: a transfer is queued, then a peer with a key of its own
/// that names another peer's node id delivers as many fast-confirms as the lane holds for one sender, then the other
/// peer delivers one.  The other peer's is served before the transfer, from the lane.  The fast-confirms are of
/// witnesses off the schedule, which the chain ignores (and logs) before checking a signature
BOOST_AUTO_TEST_CASE( fast_confirms_counted_by_the_key_of_their_sender_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto honest = make_peer( "peer" );
    connect_in_sync( *honest );
    auto namesake = make_peer( "peer with a key of its own naming the other's node id" );
    namesake->hello().node_id = honest->node_id();
    connect_in_sync( *namesake );

    // as many as the lane holds for one sender (two blocks' worth from every witness)
    const size_t lane_count = 2 * HIVE_MAX_WITNESSES;
    witness_block_approve_operation approve;
    approve.block_id = head_block_id();
    approve.witness = "alice";
    std::vector< full_transaction_ptr > namesake_approvals;
    for( size_t i = 0; i < lane_count; ++i )
      namesake_approvals.push_back( build_transaction( approve, get_default_expiration() - i ) );
    approve.witness = "bob";
    const full_transaction_ptr honest_approval = build_transaction( approve, get_default_expiration() );
    const item_hash_t honest_hash = honest_approval->get_legacy_transaction_message_hash();
    const std::vector< full_transaction_ptr > transfers_queued = transfers( "queued before the fast-confirms", 1 );

    write_order order;
    const auto recorder = fc::shared_ptr< ignored_fast_confirm_recorder >( new ignored_fast_confirm_recorder( "bob", "honest", order ) );
    fc::logger logger = fc::logger::get();
    const fc::log_level level = logger.get_log_level();
    if( !logger.is_enabled( fc::log_level::info ) )
      logger.set_log_level( fc::log_level::info );
    logger.add_appender( recorder );
    BOOST_SCOPE_EXIT( &logger, &recorder, level ) { logger.remove_appender( recorder ); logger.set_log_level( level ); } BOOST_SCOPE_EXIT_END

    const uint32_t stall_at = get_block_num() + 1;
    {
      chain_stall stall( *db, get_chain_plugin(), stall_at );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
      get_chain_plugin().queue_transaction( std::make_shared< recorded_transaction >( transfers_queued[ 0 ], "", "t0", order ) );
      namesake->provide( namesake_approvals );
      namesake->advertise( hashes_of( namesake_approvals ) );
      BOOST_REQUIRE( wait_until( [&]()
      {
        return std::all_of( namesake_approvals.begin(), namesake_approvals.end(),
                            [&]( const full_transaction_ptr& approval ) { return namesake->was_requested( approval->get_legacy_transaction_message_hash() ); } );
      }, reply_timeout ) );
      // the replies are submitted as the node reads them, before the other peer's below
      fc::usleep( fc::milliseconds( 500 ) );
      honest->provide( { honest_approval } );
      honest->advertise( { honest_hash } );
      BOOST_REQUIRE( wait_until( [&]() { return honest->was_requested( honest_hash ); }, reply_timeout ) );
      fc::usleep( fc::milliseconds( 500 ) );
      BOOST_REQUIRE( stall.holding() );
      BOOST_REQUIRE_EQUAL( order.size(), 0u );
    }
    BOOST_REQUIRE( wait_until( [&]() { return order.size() == 2; }, reply_timeout ) );
    BOOST_CHECK_LT( order.position( "honest" ), order.position( "t0" ) );
    require_kept( *honest );
  } );
}

/// A peer that delivered GRAPHENE_NET_MAX_UNJUDGED_TRANSACTIONS_PER_PEER transactions that wait for validation is asked
/// for no more while the chain is held, although it advertised more, and is kept; once the chain judges some, the node
/// asks it for the rest
BOOST_AUTO_TEST_CASE( unjudged_transactions_bounded_per_peer_test )
{
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { "0" } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    const size_t bound = GRAPHENE_NET_MAX_UNJUDGED_TRANSACTIONS_PER_PEER;
    BOOST_REQUIRE_LT( bound, size_t( graphene::net::node_configuration().maximum_transactions_in_flight ) );
    const std::vector< full_transaction_ptr > flood = transfers( "unjudged", bound + 200 );
    auto source = make_peer( "flooding peer" );
    source->hello().defers_transaction_replies = true;
    connect_in_sync( *source );
    source->provide( flood );
    const uint32_t stall_at = get_block_num() + 1;
    {
      chain_stall stall( *db, get_chain_plugin(), stall_at );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );
      source->advertise( hashes_of( flood ) );
      BOOST_REQUIRE( wait_until( [&]() { return transactions_requested( *source, fc::time_point() ) >= bound; }, reply_timeout ) );
      fc::usleep( quiet_period );
      BOOST_CHECK_EQUAL( transactions_requested( *source, fc::time_point() ), bound );
      BOOST_CHECK( !source->closed() );
      BOOST_REQUIRE( stall.holding() );
    }
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return transactions_requested( *source, fc::time_point() ) == flood.size(); }, reply_timeout ),
                           "requested " << transactions_requested( *source, fc::time_point() ) << " of " << flood.size() );
    require_kept( *source );
  } );
}

/// A transaction with more signatures than the authorities it requires can use (max_pending_transaction_signatures())
/// is refused before any key is recovered from it, from a peer and at the API: it is not advertised, it is recorded as
/// failed (another peer advertising it is not asked for it), the peer that delivered it is kept, and the API's exception
/// doesn't carry it
BOOST_AUTO_TEST_CASE( transaction_over_the_signature_bound_refused_before_key_recovery_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    // room for a transaction of a few thousand signatures, published with the next block; production then stops so no
    // witness schedule update sets it back
    schedule_debug_update( []( hive::chain::database& db )
    {
      db.modify( db.get_dynamic_global_properties(), []( hive::chain::dynamic_global_property_object& gpo )
      {
        gpo.set_maximum_block_size( HIVE_MAX_BLOCK_SIZE );
      } );
    } );
    wait_for_block_num( get_block_num() + 1 );
    stop_block_production();
    BOOST_REQUIRE_EQUAL( get_chain_plugin().get_published_maximum_block_size(), uint32_t( HIVE_MAX_BLOCK_SIZE ) );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto other_source = make_peer( "other source" );
    connect_in_sync( *other_source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    transfer_operation transfer;
    transfer.from = HIVE_INIT_MINER_NAME;
    transfer.to = HIVE_NULL_ACCOUNT;
    transfer.amount = ASSET( "0.001 TESTS" );
    signed_transaction unsigned_tx;
    db->with_read_lock( [&]()
    {
      unsigned_tx.set_expiration( db->head_block_time() + get_default_expiration() );
      unsigned_tx.set_reference_block( db->head_block_id() );
    } );
    unsigned_tx.operations.emplace_back( transfer );
    const full_transaction_ptr over_bound =
      hive::chain::full_transaction_type::create_from_signed_transaction( unsigned_tx, hive::protocol::pack_type::hf26, false );
    const size_t bound = hive::chain::max_pending_transaction_signatures( *over_bound );
    std::vector< fc::ecc::private_key > keys{ init_account_priv_key };
    for( size_t i = 0; i < bound; ++i )
      keys.push_back( fc::ecc::private_key::regenerate( fc::sha256::hash( "redundant signer " + std::to_string( i ) ) ) );
    over_bound->sign_transaction( keys, db->get_chain_id(), hive::protocol::pack_type::hf26 );
    BOOST_REQUIRE_EQUAL( over_bound->get_transaction().signatures.size(), bound + 1 );
    const item_hash_t hash = over_bound->get_legacy_transaction_message_hash();

    source->provide( { over_bound } );
    const uint64_t recovered_before = hive::chain::full_transaction_type::get_number_of_signatures_recovered();
    source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return source->was_requested( hash ); }, reply_timeout ) );
    fc::usleep( quiet_period );
    other_source->provide( { over_bound } );
    other_source->advertise( { hash } );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );
    BOOST_CHECK( !observer->was_advertised( hash ) );
    BOOST_CHECK_EQUAL( times_requested( *other_source, hash ), 0u );
    require_kept( *source );

    const signed_transaction tx = over_bound->get_transaction();
    bool thrown = false;
    try
    {
      full_transaction_ptr result;
      get_chain_plugin().determine_encoding_and_accept_transaction( result, tx, []( bool ) {},
                                                                    hive::plugins::chain::chain_plugin::lock_type::fc );
    }
    catch( const fc::exception& e )
    {
      thrown = true;
      const std::string signature = fc::json::to_string( fc::variant( tx.signatures.front() ) );
      BOOST_CHECK( e.to_detail_string().find( signature.substr( 1, signature.size() - 2 ) ) == std::string::npos );
    }
    BOOST_CHECK( thrown );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( hive::chain::full_transaction_type::get_number_of_signatures_recovered(), recovered_before );
  } );
}

/// A transaction the client broadcasts that no peer could be sent (larger than
/// GRAPHENE_NET_MAX_RELAYED_TRANSACTION_SIZE) is neither advertised nor cached: a peer asking for it is told it is not
/// available.  A transaction broadcast after it is advertised as usual
BOOST_AUTO_TEST_CASE( transaction_too_large_to_send_not_relayed_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    custom_operation large;
    large.required_auths.insert( HIVE_INIT_MINER_NAME );
    large.data.resize( GRAPHENE_NET_MAX_RELAYED_TRANSACTION_SIZE );
    const full_transaction_ptr too_large = build_transaction( large, get_default_expiration() );
    BOOST_REQUIRE_GT( too_large->get_transaction_size(), size_t( GRAPHENE_NET_MAX_RELAYED_TRANSACTION_SIZE ) );
    const full_transaction_ptr usual = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                       "broadcast after a large one", get_default_expiration() );
    const item_hash_t too_large_hash = too_large->get_legacy_transaction_message_hash();
    p2p().broadcast_transaction( too_large );
    p2p().broadcast_transaction( usual );
    BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( usual->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    BOOST_CHECK( !observer->was_advertised( too_large_hash ) );

    observer->send( fetch_items_message( trx_message_type, { too_large_hash } ) );
    BOOST_REQUIRE( observer->wait_for( item_not_available_message_type, reply_timeout ) );
    BOOST_CHECK( observer->received_as< item_not_available_message >().front().requested_item.item_hash == too_large_hash );
    BOOST_CHECK_EQUAL( observer->count( trx_message_type ), 0u );
    require_kept( *observer );
  } );
}

/// D17: below the threshold the node asks for no more transactions than fit under it with those already on their
/// way: a peer that has sent none yet is expected to send ones of the mean size of those peers sent that validated,
/// GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE while there are none (as here), so with a threshold smaller than that
/// the headroom is used up by the first transaction requested.  What it expects on their way
/// doesn't stop the empty pool fetching: the gate's minimum asks for the rest, but no sooner than
/// GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS after the last pass that asked for some of its minimum, however
/// soon more is advertised
BOOST_AUTO_TEST_CASE( transaction_fetch_headroom_test )
{
  const uint64_t threshold = 2 * 1024;
  BOOST_REQUIRE_LT( threshold, uint64_t( GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE ) );
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "transaction source" );
    connect_active( *source );
    const auto withheld = []( int first, int count )
    {
      std::vector< item_hash_t > hashes;
      for( int i = first; i < first + count; ++i )
        hashes.push_back( fc::ripemd160::hash( "withheld transaction " + std::to_string( i ) ) );
      return hashes;
    };
    const auto all_requested = [&]( const std::vector< item_hash_t >& hashes )
    {
      return std::all_of( hashes.begin(), hashes.end(), [&]( const item_hash_t& hash ) { return source->was_requested( hash ); } );
    };
    const std::vector< item_hash_t > first = withheld( 0, 3 );
    source->advertise( first );
    BOOST_REQUIRE( wait_until( [&]() { return all_requested( first ); }, reply_timeout ) );
    const std::vector< item_hash_t > second = withheld( 3, 3 );
    source->advertise( second );
    BOOST_REQUIRE( wait_until( [&]() { return all_requested( second ); }, reply_timeout ) );
    BOOST_CHECK_EQUAL( get_chain_plugin().get_published_pending_transactions_size(), 0u );

    std::vector< fc::time_point > request_times;
    for( const received_message& r : source->received( fetch_items_message_type ) )
      if( r.msg.as< fetch_items_message >().item_type == trx_message_type )
        request_times.push_back( r.time );
    BOOST_REQUIRE_EQUAL( request_times.size(), 2u );
    // the interval less what delivering the first request may have taken
    BOOST_CHECK_GE( ( request_times[ 1 ] - request_times[ 0 ] ).count(),
                    fc::milliseconds( GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS * 4 / 5 ).count() );
    for( const item_hash_t& hash : first )
      BOOST_CHECK_EQUAL( times_requested( *source, hash ), 1u );
    for( const item_hash_t& hash : second )
      BOOST_CHECK_EQUAL( times_requested( *source, hash ), 1u );
  } );
}

/// Fallback (category 2): a peer that answers item_not_available for an advertised transaction loses
/// nothing but the request; the node fetches the transaction from the other peer that advertised it
BOOST_AUTO_TEST_CASE( fallback_after_not_available_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::mutex included_mutex;
    std::set< transaction_id_type > included;
    auto block_conn = db->add_post_apply_block_handler( [&]( const block_notification& note )
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      for( const full_transaction_ptr& transaction : note.full_block->get_full_transactions() )
        included.insert( transaction->get_transaction_id() );
    }, get_chain_plugin(), 0 );
    BOOST_SCOPE_EXIT( &block_conn ) { hive::utilities::disconnect_signal( block_conn ); } BOOST_SCOPE_EXIT_END

    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "fallback",
                                                            get_default_expiration() );
    const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
    auto empty_handed = make_peer( "empty-handed peer" );
    empty_handed->stop_withholding();
    connect_active( *empty_handed );
    auto holder = make_peer( "holder" );
    holder->provide( { transaction } );
    connect_active( *holder );

    empty_handed->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return empty_handed->was_requested( hash ); }, reply_timeout ) );
    holder->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]()
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      return included.count( transaction->get_transaction_id() ) != 0;
    }, fc::seconds( 30 ) ) );
    BOOST_CHECK( holder->was_requested( hash ) );
    BOOST_CHECK( !empty_handed->closed() );
  } );
}

/// D17 (T): a peer that answers item_not_available for transactions it advertised is demoted: for
/// GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC (10 s) it is asked for no transactions, however many more it advertises.
/// When another peer then delivers each of them, every answer is a strike, and the
/// GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES-th (3rd) time it answers so it is disconnected. So it holds the node's
/// requests, and the fetch gate's headroom, for nothing only a few times. The peer that delivers what it advertises is
/// asked for each transaction meanwhile
BOOST_AUTO_TEST_CASE( unavailable_advertised_items_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto empty_handed = make_peer( "peer advertising transactions it doesn't have" );
    empty_handed->hello().keeps_transactions_by_time = true;
    empty_handed->stop_withholding();
    connect_active( *empty_handed );
    auto delivering = make_peer( "peer delivering what it advertises" );
    connect_active( *delivering );

    const fc::microseconds demotion = fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC );
    const fc::time_point deadline = fc::time_point::now() + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC * GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES ) +
                                    reply_timeout;
    std::vector< item_hash_t > delivered;
    // every half second the empty-handed peer advertises a new transaction first, the delivering one after it was
    // asked of the first (or at once while that one is demoted)
    for( int round = 0; !empty_handed->closed() && fc::time_point::now() < deadline; ++round )
    {
      const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                              "delivered " + std::to_string( round ), get_default_expiration() );
      const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
      empty_handed->advertise( { hash } );
      wait_until( [&]() { return empty_handed->was_requested( hash ); }, fc::milliseconds( 300 ) );
      delivering->provide( { transaction } );
      delivering->advertise( { hash } );
      delivered.push_back( hash );
      fc::usleep( fc::milliseconds( 500 ) );
    }
    require_closed_with( *empty_handed, "advertising items you don't have" );

    // its transaction requests came in one burst per strike (each answered at once), a demotion apart
    std::vector< fc::time_point > bursts;
    for( const received_message& r : empty_handed->received( fetch_items_message_type ) )
      if( r.msg.as< fetch_items_message >().item_type == trx_message_type && ( bursts.empty() || r.time - bursts.back() > fc::seconds( 1 ) ) )
        bursts.push_back( r.time );
    BOOST_CHECK_EQUAL( bursts.size(), size_t( GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES ) );
    for( size_t k = 1; k < bursts.size(); ++k )
      BOOST_CHECK_MESSAGE( bursts[ k ] - bursts[ k - 1 ] >= demotion - fc::milliseconds( 100 ),
                           "asked again " << ( bursts[ k ] - bursts[ k - 1 ] ).count() / 1000 << " ms after strike " << k );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( delivered.begin(), delivered.end(), [&]( const item_hash_t& hash ) { return delivering->was_requested( hash ); } );
    }, reply_timeout ) );
    require_kept( *delivering );
  } );
}

/// (T) Peers that answer item_not_available for transactions they advertised, which no other peer delivers (they left
/// the caches of all of them), are demoted for each answer and take no strike: eight such peers answering so three
/// times, a demotion apart, are all kept with no strikes
BOOST_AUTO_TEST_CASE( not_available_items_nobody_delivers_are_no_strike_test )
{
  const size_t peer_count = GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT + 3;
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::vector< std::unique_ptr< test_peer > > peers;
    for( size_t i = 0; i < peer_count; ++i )
    {
      peers.push_back( make_peer( "peer whose cache lost what it advertised " + std::to_string( i ) ) );
      peers.back()->stop_withholding();
      connect_active( *peers.back() );
    }
    fc::time_point last_round;
    for( uint32_t round = 0; round < GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES; ++round )
    {
      BOOST_TEST_CONTEXT( "round " << round )
      {
        if( last_round != fc::time_point() )
          fc::usleep( last_round + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) - fc::time_point::now() );
        last_round = fc::time_point::now();
        std::vector< item_hash_t > hashes;
        for( size_t i = 0; i < peer_count; ++i )
        {
          hashes.push_back( fc::ripemd160::hash( "left the cache " + std::to_string( round ) + "/" + std::to_string( i ) ) );
          peers[ i ]->advertise( { hashes.back() } );
        }
        for( size_t i = 0; i < peer_count; ++i )
          BOOST_REQUIRE( wait_until( [&]() { return peers[ i ]->was_requested( hashes[ i ] ); }, reply_timeout ) );
        fc::usleep( fc::milliseconds( 500 ) );
        for( size_t i = 0; i < peer_count; ++i )
        {
          BOOST_REQUIRE_MESSAGE( !peers[ i ]->closed(), "peer " << i << " was disconnected" );
          const fc::variant_object info = peer_info( *peers[ i ] );
          BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
          BOOST_CHECK( info[ "transaction_fetching_demoted" ].as_bool() );
        }
      }
    }
    for( const auto& peer : peers )
      require_kept( *peer );
  } );
}

/// (T) Past GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT (5) disconnects for strikes within the breaker window
/// (60 s), a peer that reaches GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES is kept, demoted: of seven peers that each
/// answer item_not_available three times, a demotion apart, for transactions another peer then delivers, five are
/// disconnected and two kept
BOOST_AUTO_TEST_CASE( withholding_disconnect_breaker_test )
{
  const size_t peer_count = GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT + 2;
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::vector< std::unique_ptr< test_peer > > withholding;
    for( size_t i = 0; i < peer_count; ++i )
    {
      withholding.push_back( make_peer( "withholding peer " + std::to_string( i ) ) );
      withholding.back()->hello().keeps_transactions_by_time = true;
      withholding.back()->stop_withholding();
      connect_active( *withholding.back() );
    }
    auto holder = make_peer( "peer delivering what the others withheld" );
    connect_active( *holder );

    fc::time_point last_round;
    for( uint32_t round = 0; round < GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES; ++round )
    {
      BOOST_TEST_CONTEXT( "round " << round )
      {
        if( last_round != fc::time_point() )
          fc::usleep( last_round + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 2 ) - fc::time_point::now() );
        last_round = fc::time_point::now();
        std::vector< full_transaction_ptr > transactions;
        std::vector< item_hash_t > hashes;
        for( size_t i = 0; i < peer_count; ++i )
        {
          transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                  "withheld " + std::to_string( round ) + "/" + std::to_string( i ), get_default_expiration() ) );
          hashes.push_back( transactions.back()->get_legacy_transaction_message_hash() );
          withholding[ i ]->advertise( { hashes.back() } );
        }
        for( size_t i = 0; i < peer_count; ++i )
          BOOST_REQUIRE( wait_until( [&]() { return withholding[ i ]->was_requested( hashes[ i ] ); }, reply_timeout ) );
        holder->provide( transactions );
        holder->advertise( hashes );
        if( round + 1 < GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES )
          for( size_t i = 0; i < peer_count; ++i )
            BOOST_REQUIRE( wait_until( [&]() { return peer_info( *withholding[ i ] )[ "withholding_strikes" ].as_uint64() == round + 1; },
                                       reply_timeout ) );
      }
    }
    const auto closed_count = [&]()
    {
      return size_t( std::count_if( withholding.begin(), withholding.end(), []( const auto& peer ) { return peer->closed(); } ) );
    };
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return closed_count() >= GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT; }, reply_timeout ),
                           closed_count() << " peers were disconnected" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( closed_count(), size_t( GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT ) );
    for( const auto& peer : withholding )
    {
      if( peer->closed() )
        require_closed_with( *peer, "advertising items you don't have" );
      else
      {
        const fc::variant_object info = peer_info( *peer );
        BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), uint64_t( GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES ) );
        BOOST_CHECK( info[ "transaction_fetching_demoted" ].as_bool() );
      }
    }
    require_kept( *holder );
  } );
}

/// A peer whose hello doesn't say its transaction cache keeps items for a fixed time
/// (GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME), as a node whose cache expires by block count, is only demoted for
/// answering item_not_available for a transaction it advertised, also when another peer then delivers it and the chain
/// accepts it: answering so for one more transaction than GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES, a demotion apart,
/// it takes no strike and is kept
BOOST_AUTO_TEST_CASE( not_available_transactions_from_block_count_cache_only_demote_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::mutex included_mutex;
    std::set< transaction_id_type > included;
    auto block_conn = db->add_post_apply_block_handler( [&]( const block_notification& note )
    {
      std::lock_guard< std::mutex > guard( included_mutex );
      for( const full_transaction_ptr& transaction : note.full_block->get_full_transactions() )
        included.insert( transaction->get_transaction_id() );
    }, get_chain_plugin(), 0 );
    BOOST_SCOPE_EXIT( &block_conn ) { hive::utilities::disconnect_signal( block_conn ); } BOOST_SCOPE_EXIT_END

    auto lost = make_peer( "peer whose cache expires by block count" );
    lost->stop_withholding();
    connect_active( *lost );
    auto holder = make_peer( "peer delivering what the first one no longer has" );
    connect_active( *holder );

    fc::time_point last_round;
    for( uint32_t round = 0; round <= GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES; ++round )
    {
      BOOST_TEST_CONTEXT( "round " << round )
      {
        if( last_round != fc::time_point() )
          fc::usleep( last_round + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) - fc::time_point::now() );
        last_round = fc::time_point::now();
        const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                                "left the cache " + std::to_string( round ), get_default_expiration() );
        const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
        lost->advertise( { hash } );
        BOOST_REQUIRE( wait_until( [&]() { return lost->was_requested( hash ); }, reply_timeout ) );
        holder->provide( { transaction } );
        holder->advertise( { hash } );
        BOOST_REQUIRE( wait_until( [&]() { return holder->was_requested( hash ); }, reply_timeout ) );
        BOOST_CHECK( peer_info( *lost )[ "transaction_fetching_demoted" ].as_bool() );
        BOOST_REQUIRE( wait_until( [&]()
        {
          std::lock_guard< std::mutex > guard( included_mutex );
          return included.count( transaction->get_transaction_id() ) != 0;
        }, fc::seconds( 30 ) ) );
        BOOST_REQUIRE_MESSAGE( !lost->closed(), "the peer was disconnected" );
        BOOST_CHECK_EQUAL( peer_info( *lost )[ "withholding_strikes" ].as_uint64(), 0u );
      }
    }
    require_kept( *lost );
    require_kept( *holder );
  } );
}

/// (T) A transaction the node advertised is served to a peer that asks for it a minute later, after 25 blocks: the
/// transaction cache keeps it for GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_DURATION_SEC however many blocks pass, not for
/// GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS (20)
BOOST_AUTO_TEST_CASE( advertised_transaction_served_after_many_blocks_test )
{
  const uint32_t blocks = GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS + 5;
  static_assert( GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_DURATION_SEC > ( GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS + 5 ) * HIVE_BLOCK_INTERVAL + 5 );
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );
    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "kept",
                                                            get_default_expiration() );
    const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
    source->provide( { transaction } );
    source->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return observer->was_advertised( hash ); }, reply_timeout ) );
    const fc::time_point advertised = fc::time_point::now();
    const uint32_t head = get_block_num();

    BOOST_REQUIRE_MESSAGE( head_reaches( head + blocks, fc::seconds( ( blocks + 5 ) * HIVE_BLOCK_INTERVAL ) ), "head is " << get_block_num() );
    BOOST_REQUIRE_GE( ( fc::time_point::now() - advertised ).count(), fc::seconds( GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * 60 ).count() );
    const size_t replies_before = observer->count( trx_message_type );
    observer->send( fetch_items_message( trx_message_type, { hash } ) );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]()
    {
      return observer->count( trx_message_type ) > replies_before || observer->count( item_not_available_message_type ) != 0;
    }, reply_timeout ), "the node did not answer" );
    BOOST_REQUIRE_EQUAL( observer->count( item_not_available_message_type ), 0u );
    BOOST_CHECK( observer->received( trx_message_type ).back().msg.as_trx_message().full_transaction->get_transaction_id() ==
                 transaction->get_transaction_id() );
  } );
}

/// D17: peers that advertise transactions and never deliver them can't use up the fetch gate's headroom for free: a
/// request to a peer that has sent no transaction counts as one of the mean size of those peers sent that validated,
/// not of GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE. With 66 such peers each holding a full window of requests (8,
/// by their own estimate: worth more than the threshold at that starting guess), a peer that delivers is still asked
/// for its whole new inventory in one request, not for the gate's minimum per recheck
BOOST_AUTO_TEST_CASE( withholding_peers_headroom_test )
{
  const uint64_t threshold = 4 * 1024 * 1024;
  const size_t withholding_count = 66;
  const size_t window = GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH / GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE;
  const size_t batch_size = 100;
  BOOST_REQUIRE_GT( uint64_t( withholding_count * window ) * GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE, threshold );
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "delivering peer" );
    connect_active( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );
    const auto transfers = [&]( const std::string& memo, size_t count )
    {
      std::vector< full_transaction_ptr > transactions;
      for( size_t i = 0; i < count; ++i )
        transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                memo + " " + std::to_string( i ), get_default_expiration() ) );
      return transactions;
    };
    const auto hashes_of = []( const std::vector< full_transaction_ptr >& transactions )
    {
      std::vector< item_hash_t > hashes;
      for( const full_transaction_ptr& transaction : transactions )
        hashes.push_back( transaction->get_legacy_transaction_message_hash() );
      return hashes;
    };

    // the node validates transactions the source delivers, which sets the size it expects of a new peer's
    const std::vector< full_transaction_ptr > warm_up = transfers( "warm-up", 100 );
    const std::vector< item_hash_t > warm_up_hashes = hashes_of( warm_up );
    source->provide( warm_up );
    source->advertise( warm_up_hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( warm_up_hashes.begin(), warm_up_hashes.end(), [&]( const item_hash_t& hash ) { return observer->was_advertised( hash ); } );
    }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > withholding;
    std::vector< std::vector< item_hash_t > > withheld( withholding_count );
    for( size_t i = 0; i < withholding_count; ++i )
    {
      withholding.push_back( make_peer( "withholding peer " + std::to_string( i ) ) );
      connect_active( *withholding.back() );
      for( size_t j = 0; j < window; ++j )
        withheld[ i ].push_back( fc::ripemd160::hash( "withheld " + std::to_string( i ) + "/" + std::to_string( j ) ) );
    }
    for( size_t i = 0; i < withholding_count; ++i )
      withholding[ i ]->advertise( withheld[ i ] );
    BOOST_REQUIRE( wait_until( [&]()
    {
      for( size_t i = 0; i < withholding_count; ++i )
        if( !std::all_of( withheld[ i ].begin(), withheld[ i ].end(), [&]( const item_hash_t& hash ) { return withholding[ i ]->was_requested( hash ); } ) )
          return false;
      return true;
    }, reply_timeout ) );

    // while their requests are outstanding (until active_ignored_request_timeout, 6 s), the source advertises more
    const std::vector< full_transaction_ptr > batch = transfers( "batch", batch_size );
    const std::vector< item_hash_t > batch_hashes = hashes_of( batch );
    source->provide( batch );
    source->advertise( batch_hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( batch_hashes.begin(), batch_hashes.end(), [&]( const item_hash_t& hash ) { return source->was_requested( hash ); } );
    }, reply_timeout ) );
    for( const fetch_items_message& request : source->received_as< fetch_items_message >() )
      if( std::find( request.items_to_fetch.begin(), request.items_to_fetch.end(), batch_hashes.front() ) != request.items_to_fetch.end() )
      {
        BOOST_CHECK_GT( request.items_to_fetch.size(), size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
        BOOST_CHECK_EQUAL( request.items_to_fetch.size(), batch_size );
        break;
      }
  } );
}

/// D17: the size the node expects of a peer's transactions moves only with those the chain accepted.  Peers that
/// delivered large transactions that failed validation (no reason to drop them, and none is fetched again) are still
/// expected to send transactions of the size of those that validated: the requests they then hold take little of the
/// headroom, so another peer's batch below the threshold is requested in one request, more than the gate's minimum.
/// There are several of them, each holding less than its share of the headroom (transaction_fetch_gate::peer_share()),
/// so their requests at the size of their invalid transactions would hold all of it.  (One larger than the chain
/// accepts at all can't be sent here: the testnet's voted block size is the message limit.)
BOOST_AUTO_TEST_CASE( invalid_large_transactions_leave_the_headroom_test )
{
  const uint64_t threshold = 256 * 1024;
  const size_t large_size = 60 * 1024;
  const size_t large_count = 4;
  const size_t batch_size = 100;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "delivering peer" );
    connect_active( *source );
    std::vector< std::unique_ptr< test_peer > > large;
    for( size_t i = 0; i < large_count; ++i )
    {
      large.push_back( make_peer( "peer delivering large invalid transactions " + std::to_string( i ) ) );
      connect_active( *large.back() );
    }
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    // the node validates transactions the source delivers, which sets the size it expects of a new peer's
    const std::vector< full_transaction_ptr > warm_up = transfers( "warm-up", 100 );
    const std::vector< item_hash_t > warm_up_hashes = hashes_of( warm_up );
    source->provide( warm_up );
    source->advertise( warm_up_hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( warm_up_hashes.begin(), warm_up_hashes.end(), [&]( const item_hash_t& hash ) { return observer->was_advertised( hash ); } );
    }, reply_timeout ) );

    const auto wrongly_signed_post = [&]( const std::string& permlink, size_t body_size )
    {
      comment_operation post;
      post.author = HIVE_INIT_MINER_NAME;
      post.permlink = permlink;
      post.parent_permlink = "test";
      post.title = "large";
      post.body = std::string( body_size, 'x' );
      signed_transaction transaction;
      transaction.operations.emplace_back( post );
      db->with_read_lock( [&]()
      {
        transaction.set_reference_block( db->head_block_id() );
        transaction.set_expiration( db->head_block_time() + get_default_expiration() );
      } );
      const full_transaction_ptr full = full_transaction_type::create_from_signed_transaction( transaction, serialization_type::hf26, false );
      full->sign_transaction( { fc::ecc::private_key::generate() }, db->get_chain_id(), serialization_type::hf26 );
      return full;
    };
    std::vector< std::vector< item_hash_t > > invalid_hashes;
    for( size_t i = 0; i < large_count; ++i )
    {
      std::vector< full_transaction_ptr > invalid;
      for( int j = 0; j < 4; ++j )
        invalid.push_back( wrongly_signed_post( "large-" + std::to_string( i ) + "-" + std::to_string( j ), large_size ) );
      invalid_hashes.push_back( hashes_of( invalid ) );
      large[ i ]->provide( invalid );
      large[ i ]->advertise( invalid_hashes.back() );
    }
    BOOST_REQUIRE( wait_until( [&]()
    {
      for( size_t i = 0; i < large_count; ++i )
        for( const item_hash_t& hash : invalid_hashes[ i ] )
          if( !large[ i ]->was_requested( hash ) )
            return false;
      return true;
    }, reply_timeout ) );
    // their validation ends; one is offered again and not fetched again
    fc::usleep( quiet_period );
    large[ 0 ]->advertise( { invalid_hashes[ 0 ].back() } );

    // each advertises a window of transactions it withholds, so the requests the node sends for them stay outstanding
    for( size_t i = 0; i < large_count; ++i )
    {
      std::vector< item_hash_t > withheld;
      for( int j = 0; j < 8; ++j )
        withheld.push_back( fc::ripemd160::hash( "withheld after large " + std::to_string( i ) + "/" + std::to_string( j ) ) );
      large[ i ]->advertise( withheld );
    }
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( large.begin(), large.end(), [&]( const std::unique_ptr< test_peer >& peer ) { return transactions_requested( *peer, fc::time_point() ) > 4; } );
    }, reply_timeout ) );
    fc::usleep( fc::milliseconds( 2 * GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS ) );

    const std::vector< full_transaction_ptr > batch = transfers( "batch", batch_size );
    const std::vector< item_hash_t > batch_hashes = hashes_of( batch );
    source->provide( batch );
    source->advertise( batch_hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( batch_hashes.begin(), batch_hashes.end(), [&]( const item_hash_t& hash ) { return source->was_requested( hash ); } );
    }, reply_timeout ) );
    for( const fetch_items_message& request : source->received_as< fetch_items_message >() )
      if( std::find( request.items_to_fetch.begin(), request.items_to_fetch.end(), batch_hashes.front() ) != request.items_to_fetch.end() )
      {
        BOOST_CHECK_GT( request.items_to_fetch.size(), size_t( GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH ) );
        BOOST_CHECK_EQUAL( request.items_to_fetch.size(), batch_size );
        break;
      }
    BOOST_CHECK_EQUAL( times_requested( *large[ 0 ], invalid_hashes[ 0 ].back() ), 1u );
    for( size_t i = 0; i < large_count; ++i )
    {
      for( const item_hash_t& hash : invalid_hashes[ i ] )
        BOOST_CHECK( !observer->was_advertised( hash ) );
      BOOST_CHECK( !large[ i ]->closed() );
    }
  } );
}

/// D17: while the gate is closed, its minimum goes first to the peers whose deliveries the chain accepted.  With
/// 171 peers advertising fresh ids they never deliver and 7 that delivered valid transactions before, the 7 get at
/// least half of the transactions the node requests until theirs are all requested: while they have candidates
/// the others take no more than GRAPHENE_NET_GATED_FETCH_TRANSACTIONS_FOR_NEW_PEERS of each pass's minimum, and they
/// still get some of it, so a new peer can deliver
BOOST_AUTO_TEST_CASE( gated_minimum_goes_to_accepted_deliveries_first_test )
{
  const uint64_t threshold = 2 * 1024;
  const size_t delivering_count = 7;
  const size_t advertising_count = 171;
  const size_t per_peer = 10;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );
    std::vector< std::unique_ptr< test_peer > > delivering;
    for( size_t i = 0; i < delivering_count; ++i )
    {
      delivering.push_back( make_peer( "delivering peer " + std::to_string( i ) ) );
      connect_active( *delivering.back() );
    }
    std::vector< std::unique_ptr< test_peer > > advertising;
    for( size_t i = 0; i < advertising_count; ++i )
    {
      advertising.push_back( make_peer( "advertising peer " + std::to_string( i ) ) );
      connect_active( *advertising.back() );
    }

    // each delivering peer has a transaction of its own accepted
    std::vector< item_hash_t > warm_up_hashes;
    for( size_t i = 0; i < delivering_count; ++i )
    {
      const std::vector< full_transaction_ptr > warm_up = transfers( "warm-up " + std::to_string( i ), 1 );
      delivering[ i ]->provide( warm_up );
      delivering[ i ]->advertise( hashes_of( warm_up ) );
      warm_up_hashes.push_back( warm_up.front()->get_legacy_transaction_message_hash() );
    }
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( warm_up_hashes.begin(), warm_up_hashes.end(), [&]( const item_hash_t& hash ) { return observer->was_advertised( hash ); } );
    }, reply_timeout ) );

    stop_block_production();
    bool checked_while_gated = false;
    for( int attempt = 0; attempt < 3 && !checked_while_gated; ++attempt )
    {
      const uint32_t head = get_block_num();
      if( !fill_pool_over( threshold, "attempt " + std::to_string( attempt ) ) )
        continue;
      for( size_t i = 0; i < advertising_count; ++i )
      {
        std::vector< item_hash_t > fresh;
        for( size_t j = 0; j < per_peer; ++j )
          fresh.push_back( fc::ripemd160::hash( "fresh " + std::to_string( attempt ) + "/" + std::to_string( i ) + "/" + std::to_string( j ) ) );
        advertising[ i ]->advertise( fresh );
      }
      // the others' candidates are there before the delivering peers advertise theirs; the shares are counted from then
      fc::usleep( fc::milliseconds( 2 * GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS ) );
      const fc::time_point gated_since = fc::time_point::now();
      std::vector< item_hash_t > delivered_hashes;
      for( size_t i = 0; i < delivering_count; ++i )
      {
        const std::vector< full_transaction_ptr > own = transfers( "own " + std::to_string( attempt ) + "/" + std::to_string( i ), per_peer );
        const std::vector< item_hash_t > own_hashes = hashes_of( own );
        delivering[ i ]->provide( own );
        delivering[ i ]->advertise( own_hashes );
        delivered_hashes.insert( delivered_hashes.end(), own_hashes.begin(), own_hashes.end() );
      }
      const auto all_requested = [&]()
      {
        for( size_t i = 0; i < delivering_count; ++i )
          for( size_t j = 0; j < per_peer; ++j )
            if( !delivering[ i ]->was_requested( delivered_hashes[ i * per_peer + j ] ) )
              return false;
        return true;
      };
      BOOST_REQUIRE( wait_until( [&]() { return all_requested() || get_block_num() != head; }, reply_timeout ) );
      checked_while_gated = get_block_num() == head;
      if( !checked_while_gated )
        continue;

      fc::time_point last_request = gated_since;
      for( size_t i = 0; i < delivering_count; ++i )
        for( size_t j = 0; j < per_peer; ++j )
          last_request = std::max( last_request, first_request_time( *delivering[ i ], delivered_hashes[ i * per_peer + j ] ) );
      size_t to_delivering = 0;
      for( const auto& peer : delivering )
        to_delivering += transactions_requested( *peer, gated_since, last_request );
      size_t to_advertising = 0;
      size_t advertising_asked = 0;
      for( const auto& peer : advertising )
      {
        const size_t requested = transactions_requested( *peer, gated_since, last_request );
        to_advertising += requested;
        advertising_asked += requested != 0;
      }
      BOOST_TEST_MESSAGE( "requested " << to_delivering << " from the delivering peers, " << to_advertising << " from the others" );
      BOOST_CHECK_EQUAL( to_delivering, delivering_count * per_peer );
      BOOST_CHECK_GE( to_delivering, to_advertising );
      BOOST_CHECK_GT( advertising_asked, 0u );
    }
    BOOST_REQUIRE_MESSAGE( checked_while_gated, "a block came before the checks of the gated pool ended, every time" );
  } );
}

/// Two transactions a peer advertises in one inventory, the second spending what the first gives, are requested in
/// that order, so both are validated, and are relayed in that order: with the gate open, which takes the oldest
/// first, and closed, whose minimum takes the newest first and requests them in the order they were advertised
BOOST_AUTO_TEST_CASE( dependent_transactions_kept_in_order_test )
{
  const uint64_t threshold = 2 * 1024;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_active( *source );
    auto observer = make_peer( "observer" );
    connect_in_sync( *observer );

    const std::vector< std::string > accounts{ "dependent0", "dependent1", "dependent2", "dependent3" };
    for( const std::string& account : accounts )
    {
      schedule_account_create( account );
      schedule_vest( account, ASSET( "100.000 TESTS" ) );
    }
    BOOST_REQUIRE( wait_until( [&]()
    {
      bool all_created = true;
      db->with_read_lock( [&]()
      {
        for( const std::string& account : accounts )
          all_created = all_created && db->find_account( account_name_type( account ) ) != nullptr;
      } );
      return all_created;
    }, reply_timeout ) );
    wait_for_block_num( get_block_num() + 1 );

    // whether the pair (funding, spending) was requested and relayed in order; false if a block came meanwhile
    // while @p gated
    const auto relayed_in_order = [&]( const std::string& account, bool gated )
    {
      const uint32_t head = get_block_num();
      const full_transaction_ptr funding = build_transfer( HIVE_INIT_MINER_NAME, account, ASSET( "1.000 TESTS" ), "funding", get_default_expiration() );
      const full_transaction_ptr spending = build_transfer( account, HIVE_NULL_ACCOUNT, ASSET( "1.000 TESTS" ), "spending", get_default_expiration() );
      const item_hash_t first = funding->get_legacy_transaction_message_hash();
      const item_hash_t second = spending->get_legacy_transaction_message_hash();
      source->provide( { funding, spending } );
      source->advertise( { first, second } );
      BOOST_REQUIRE( wait_until( [&]() { return ( source->was_requested( first ) && source->was_requested( second ) ) || ( gated && get_block_num() != head ); },
                                 reply_timeout ) );
      if( gated && get_block_num() != head )
        return false;
      BOOST_CHECK( wait_until( [&]() { return observer->was_advertised( second ); }, reply_timeout ) );
      BOOST_CHECK( observer->was_advertised( first ) );
      if( gated )
        BOOST_CHECK_GT( get_chain_plugin().get_published_pending_transactions_size(), threshold );

      // the position of each in the node's requests to the source and in its inventories to the observer
      const auto position = []( const std::vector< std::vector< item_hash_t > >& lists, const item_hash_t& hash )
      {
        size_t index = 0;
        for( const std::vector< item_hash_t >& list : lists )
          for( const item_hash_t& listed : list )
          {
            if( listed == hash )
              return index;
            ++index;
          }
        return index;
      };
      std::vector< std::vector< item_hash_t > > requests;
      for( const fetch_items_message& request : source->received_as< fetch_items_message >() )
        requests.push_back( request.items_to_fetch );
      std::vector< std::vector< item_hash_t > > inventories;
      for( const item_ids_inventory_message& inventory : observer->received_as< item_ids_inventory_message >() )
        if( inventory.item_type == trx_message_type )
          inventories.push_back( inventory.item_hashes_available );
      BOOST_CHECK_LT( position( requests, first ), position( requests, second ) );
      BOOST_CHECK_LT( position( inventories, first ), position( inventories, second ) );
      return true;
    };

    BOOST_TEST_CONTEXT( "gate open" )
      relayed_in_order( accounts[ 0 ], false );

    stop_block_production();
    bool checked_while_gated = false;
    for( size_t attempt = 1; attempt < accounts.size() && !checked_while_gated; ++attempt )
    {
      if( !fill_pool_over( threshold, "attempt " + std::to_string( attempt ) ) )
        continue;
      BOOST_TEST_CONTEXT( "gate closed" )
        checked_while_gated = relayed_in_order( accounts[ attempt ], true );
    }
    BOOST_REQUIRE_MESSAGE( checked_while_gated, "a block came before the checks of the gated pool ended, every time" );
  } );
}

/// D17: a pass of the closed gate that was due its minimum and requested none of it doesn't hold the next one back.
/// A block advertised to the idle gated node runs such a pass; a transaction advertised right after it is
/// requested without waiting GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS after it
BOOST_AUTO_TEST_CASE( idle_gated_node_fetches_without_waiting_test )
{
  const uint64_t threshold = 2 * 1024;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { std::to_string( threshold ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto block_source = make_peer( "block source" );
    connect_active( *block_source );
    auto source = make_peer( "transaction source" );
    connect_active( *source );

    stop_block_production();
    bool checked_while_gated = false;
    for( int attempt = 0; attempt < 3 && !checked_while_gated; ++attempt )
    {
      const uint32_t head = get_block_num();
      if( !fill_pool_over( threshold, "attempt " + std::to_string( attempt ) ) )
        continue;
      // a minimum is due
      fc::usleep( fc::milliseconds( 2 * GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS ) );

      const block_id_type next_block = fake_block_id( head + 1, "advertised to the idle node " + std::to_string( attempt ) );
      block_source->advertise( block_message_type, { next_block } );
      BOOST_REQUIRE( wait_until( [&]() { return times_requested( *block_source, next_block ) != 0 || get_block_num() != head; }, reply_timeout ) );
      if( get_block_num() != head )
        continue;
      const fc::time_point block_requested = first_request_time( *block_source, next_block );

      const full_transaction_ptr transaction = transfers( "advertised to the idle node " + std::to_string( attempt ), 1 ).front();
      const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
      source->provide( { transaction } );
      source->advertise( { hash } );
      BOOST_REQUIRE( wait_until( [&]() { return source->was_requested( hash ) || get_block_num() != head; }, reply_timeout ) );
      checked_while_gated = get_block_num() == head;
      if( !checked_while_gated )
        continue;
      BOOST_REQUIRE_GT( get_chain_plugin().get_published_pending_transactions_size(), threshold );
      const fc::microseconds waited = first_request_time( *source, hash ) - block_requested;
      BOOST_TEST_MESSAGE( "requested " << waited.count() << " us after the block" );
      BOOST_CHECK_LT( waited.count(), fc::milliseconds( GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS * 3 / 4 ).count() );
    }
    BOOST_REQUIRE_MESSAGE( checked_while_gated, "a block came before the checks of the gated pool ended, every time" );
  } );
}

/// The transactions requested and not received yet count against maximum_transactions_in_flight with those waiting
/// for validation, and so do those a pass requests from the peers before: however many peers advertise, the node never
/// has more transactions outstanding than the cap
BOOST_AUTO_TEST_CASE( transactions_in_flight_cap_test )
{
  const uint32_t cap = 5;
  const size_t peer_count = 3;
  start_node( "", true, { config_line_t( { "p2p-transaction-fetch-gate-threshold", { "0" } } ),
                          config_line_t( { "p2p-max-transactions-in-flight", { std::to_string( cap ) } } ) } );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    std::vector< std::unique_ptr< test_peer > > peers;
    for( size_t i = 0; i < peer_count; ++i )
    {
      peers.push_back( make_peer( "withholding peer " + std::to_string( i ) ) );
      connect_active( *peers.back() );
    }
    for( size_t i = 0; i < peer_count; ++i )
    {
      std::vector< item_hash_t > withheld;
      for( int j = 0; j < 10; ++j )
        withheld.push_back( fc::ripemd160::hash( "withheld " + std::to_string( i ) + "/" + std::to_string( j ) ) );
      peers[ i ]->advertise( withheld );
    }
    const auto outstanding = [&]()
    {
      size_t requested = 0;
      for( const auto& peer : peers )
        requested += transactions_requested( *peer, fc::time_point() );
      return requested;
    };
    BOOST_REQUIRE( wait_until( [&]() { return outstanding() >= cap; }, reply_timeout ) );
    // well within active_ignored_request_timeout, so none of the requests timed out
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( outstanding(), size_t( cap ) );
  } );
}

/// Category 2 (fallback): peers that advertise blocks and withhold them delay a block about
/// GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS (0.4 s) in all. A withholding peer that advertises a block first is asked
/// for it; once it has kept the node waiting that long, the node asks another advertiser, and of the several idle ones
/// it asks the one that delivered it a block before, not another withholding peer that never did. The default
/// active_ignored_request_timeout (6 s) ends the first one's connection only later, when its request times out
BOOST_AUTO_TEST_CASE( withholding_block_advertisers_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto proven = connect_live_peer( "peer that delivered a block", chain );
    proven->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );

    std::vector< std::unique_ptr< test_peer > > withholding;
    for( int i = 0; i < 3; ++i )
    {
      withholding.push_back( make_peer( "withholding advertiser " + std::to_string( i ) ) );
      withholding.back()->ignore( fetch_items_message_type );
      connect_active( *withholding.back() );
    }
    withholding.front()->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *withholding.front(), id( 7 ) ) != 0; }, reply_timeout ) );
    for( size_t i = 1; i < withholding.size(); ++i )
      withholding[ i ]->advertise( block_message_type, { id( 7 ) } );
    proven->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    const fc::microseconds asked_after = first_request_time( *proven, id( 7 ) ) - first_request_time( *withholding.front(), id( 7 ) );
    BOOST_CHECK_GE( asked_after.count(), fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS - 100 ).count() );
    BOOST_CHECK_MESSAGE( asked_after < fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS + 1000 ),
                         "the peer that delivered before was asked " << asked_after.count() / 1000 << " ms after the first one" );
    for( size_t i = 1; i < withholding.size(); ++i )
      BOOST_CHECK_EQUAL( times_requested( *withholding[ i ], id( 7 ) ), 0u );
    BOOST_CHECK( !withholding.front()->closed() );
    const fc::microseconds timeout = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
    BOOST_REQUIRE_MESSAGE( withholding.front()->wait_closed( timeout + fc::seconds( 3 ) ), "the node kept the withholding peer" );
    const fc::microseconds closed_after = fc::time_point::now() - first_request_time( *withholding.front(), id( 7 ) );
    BOOST_CHECK_GE( closed_after.count(), ( timeout - fc::milliseconds( 100 ) ).count() );
    for( size_t i = 1; i < withholding.size(); ++i )
      BOOST_CHECK( !withholding[ i ]->closed() );
    require_kept( *proven );
  } );
}

/// A block first advertised by a peer that never delivered the node a block is asked of it only after
/// GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS: a peer that delivered blocks before and advertises the block within that
/// time is asked instead, and the first advertiser is not asked at all. When no proven peer advertises the block, the
/// first advertiser is asked once the wait is over
BOOST_AUTO_TEST_CASE( first_block_advertiser_waits_for_a_proven_one_test )
{
  const std::vector< block_ptr > chain = generate_chain( 8 );
  const fc::microseconds wait = fc::milliseconds( GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto proven = connect_live_peer( "peer that delivered a block", chain );
    proven->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto unproven = connect_live_peer( "peer that never delivered a block", chain );

    unproven->advertise( block_message_type, { id( 7 ) } );
    fc::usleep( fc::microseconds( wait.count() / 5 ) );
    proven->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_CHECK_EQUAL( times_requested( *proven, id( 7 ) ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *unproven, id( 7 ) ), 0u );

    const fc::time_point advertised = fc::time_point::now();
    unproven->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    const fc::microseconds asked_after = first_request_time( *unproven, id( 8 ) ) - advertised;
    BOOST_CHECK_GE( asked_after.count(), ( wait - fc::milliseconds( 50 ) ).count() );
    BOOST_CHECK_MESSAGE( asked_after < wait + fc::milliseconds( 1000 ),
                         "the only advertiser was asked " << asked_after.count() / 1000 << " ms after it advertised the block" );
    require_kept( *unproven );
  } );
}

/// A block that takes a slow peer about 3 s to deliver (a large block on a slow link) costs at most two more copies:
/// it is asked of another advertiser at the first request's deadline, 0.4 s, and of a third at the second request's,
/// 1 s later, if the slow copy hasn't come by then. With those not delivering either, three requests are outstanding
/// and the node waits for a copy. The last advertiser is never asked
BOOST_AUTO_TEST_CASE( slow_block_rerequested_at_most_twice_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds transfer_time = fc::seconds( 3 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto slow = connect_live_peer( "slow peer", chain );
    slow->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );

    std::vector< std::unique_ptr< test_peer > > others;
    for( int i = 0; i < 3; ++i )
    {
      others.push_back( make_peer( "other advertiser " + std::to_string( i ) ) );
      connect_active( *others.back() );
    }
    slow->answer_after( fetch_items_message_type, transfer_time );
    slow->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *slow, id( 7 ) ) != 0; }, reply_timeout ) );
    for( const auto& other : others )
      other->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    size_t rerequests = 0;
    size_t never_asked = 0;
    for( const auto& other : others )
    {
      rerequests += times_requested( *other, id( 7 ) );
      never_asked += times_requested( *other, id( 7 ) ) == 0;
    }
    BOOST_CHECK_GE( rerequests, 1u );
    BOOST_CHECK_LE( rerequests, 2u );
    BOOST_CHECK_GE( never_asked, 1u );
    BOOST_CHECK_EQUAL( times_requested( *slow, id( 7 ) ), 1u );
    BOOST_CHECK_GE( ( fc::time_point::now() - first_request_time( *slow, id( 7 ) ) ).count(), transfer_time.count() );
    BOOST_CHECK_EQUAL( peer_info( *slow )[ "withholding_strikes" ].as_uint64(), 0u );
    require_kept( *slow );
  } );
}

/// Two peers that withhold a block and deliver it 4.5 s after their requests, before they would time out
/// (active_ignored_request_timeout, 6 s), asked for it first and second, hold it only for their deadlines, 0.4 s and
/// 1 s: the advertiser asked third, 1.4 s after the first one, delivers it. Their copies come past their deadlines, so they
/// restore nothing: both stay deprioritized, but a late copy is no strike, as it can't be told from a slow one
BOOST_AUTO_TEST_CASE( late_withholders_rerequested_not_struck_test )
{
  const std::vector< block_ptr > chain = generate_chain( 8 );
  const fc::microseconds withheld_for = fc::milliseconds( 4500 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so both are asked before the honest peer, which never did
    auto first = connect_live_peer( "first withholder", chain );
    first->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto second = connect_live_peer( "second withholder", chain );
    second->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    auto honest = connect_live_peer( "honest advertiser", chain );

    first->answer_after( fetch_items_message_type, withheld_for );
    second->answer_after( fetch_items_message_type, withheld_for );
    first->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *first, id( 8 ) ) != 0; }, reply_timeout ) );
    second->advertise( block_message_type, { id( 8 ) } );
    honest->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );

    const fc::time_point first_asked = first_request_time( *first, id( 8 ) );
    const fc::microseconds second_asked_after = first_request_time( *second, id( 8 ) ) - first_asked;
    BOOST_CHECK_GE( second_asked_after.count(), fc::milliseconds( 300 ).count() );
    BOOST_CHECK_LT( second_asked_after.count(), fc::milliseconds( 1300 ).count() );
    const fc::microseconds honest_asked_after = first_request_time( *honest, id( 8 ) ) - first_asked;
    BOOST_CHECK_GE( honest_asked_after.count(), fc::milliseconds( 1300 ).count() );
    BOOST_CHECK_MESSAGE( honest_asked_after < fc::milliseconds( 2400 ),
                         "the honest peer was asked " << honest_asked_after.count() / 1000 << " ms after the first withholder" );
    BOOST_CHECK_EQUAL( times_requested( *honest, id( 8 ) ), 1u );

    // both late copies have come
    fc::usleep( first_request_time( *second, id( 8 ) ) + withheld_for + fc::milliseconds( 500 ) - fc::time_point::now() );
    for( const test_peer* withholder : { first.get(), second.get() } )
    {
      const fc::variant_object info = peer_info( *withholder );
      BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
      BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
      require_kept( *withholder );
    }
    const fc::variant_object honest_info = peer_info( *honest );
    BOOST_CHECK( !honest_info[ "block_fetching_deprioritized" ].as_bool() );
    BOOST_CHECK_EQUAL( honest_info[ "withholding_strikes" ].as_uint64(), 0u );
  } );
}

/// An honest peer on the node's own slow download link (its bytes coming steadily for about 8 s, as a large block's do
/// on a slow link) asked for a block first: the node asks another advertiser at the first request's deadline, 0.4 s,
/// as for any late peer, and has the block from it then, well before the slow copy. The slow copy keeps coming past
/// the request timeout (active_ignored_request_timeout, 6 s), which a download still arriving extends up to the ceiling
/// (GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING, 12 s): when it completes the slow peer is only
/// deprioritized for blocks, neither struck nor disconnected. The advertiser after the one that delivered is never
/// asked
BOOST_AUTO_TEST_CASE( slow_link_peer_rerequested_not_struck_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds download_time = fc::seconds( 8 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    throttling_relay link( peer_thread, node_endpoint() );
    auto slow = connect_proven_peer_through( link, "peer on the node's slow link", chain, 6 );

    std::vector< std::unique_ptr< test_peer > > others;
    for( int i = 0; i < 2; ++i )
      others.push_back( connect_live_peer( "other advertiser " + std::to_string( i ), chain ) );
    stream_through( link, chain[ 6 ], download_time );
    slow->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *slow, id( 7 ) ) != 0; }, reply_timeout ) );
    for( const auto& other : others )
      other->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );

    const fc::time_point asked = first_request_time( *slow, id( 7 ) );
    const fc::microseconds took = fc::time_point::now() - asked;
    BOOST_CHECK_MESSAGE( took < fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS + 1500 ),
                         "the block arrived " << took.count() / 1000 << " ms after the first request" );
    BOOST_CHECK_EQUAL( times_requested( *others[ 0 ], id( 7 ) ) + times_requested( *others[ 1 ], id( 7 ) ), 1u );

    // its copy completes about download_time after the request, past the request timeout and short of the ceiling
    BOOST_REQUIRE_LT( download_time.count(), fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS *
                                                          GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING ).count() - 2000000 );
    fc::usleep( asked + download_time + fc::milliseconds( 1500 ) - fc::time_point::now() );
    const fc::variant_object info = peer_info( link.node_side_endpoint() );
    BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
    BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
    BOOST_CHECK_EQUAL( times_requested( *slow, id( 7 ) ), 1u );
    require_kept( *slow );
    for( const auto& other : others )
      require_kept( *other );
  } );
}

/// Three peers that withhold a block silently, asked for it first, hold it for their deadlines in a row, 0.4 + 1 + 2 s:
/// then three requests are outstanding, the most a block gets. The honest advertiser is asked once the first one's
/// request times out (6 s after it) and frees its place, the third one's deadline having passed before that. Without
/// the cap's bound each would hold the block until its own request timed out
BOOST_AUTO_TEST_CASE( silent_withholders_rerequested_within_cap_test )
{
  const std::vector< block_ptr > chain = generate_chain( 9 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so all are asked before the honest peer, which never did
    std::vector< std::unique_ptr< test_peer > > withholding;
    for( uint32_t i = 0; i < 3; ++i )
    {
      withholding.push_back( connect_live_peer( "withholder " + std::to_string( i ), chain ) );
      withholding.back()->advertise( block_message_type, { id( 6 + i ) } );
      BOOST_REQUIRE_MESSAGE( head_reaches( 6 + i ), "head is " << get_block_num() );
      withholding.back()->ignore( fetch_items_message_type );
    }
    auto honest = connect_live_peer( "honest advertiser", chain );

    withholding.front()->advertise( block_message_type, { id( 9 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *withholding.front(), id( 9 ) ) != 0; }, reply_timeout ) );
    for( size_t i = 1; i < withholding.size(); ++i )
      withholding[ i ]->advertise( block_message_type, { id( 9 ) } );
    honest->advertise( block_message_type, { id( 9 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 9 ), "head is " << get_block_num() );

    const fc::microseconds cap_total = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
    BOOST_REQUIRE_LT( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS + GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS * ( 1 + 2 ), cap_total.count() / 1000 );
    const fc::microseconds honest_asked_after = first_request_time( *honest, id( 9 ) ) - first_request_time( *withholding.front(), id( 9 ) );
    BOOST_CHECK_GE( honest_asked_after.count(), ( cap_total - fc::milliseconds( 100 ) ).count() );
    BOOST_CHECK_MESSAGE( honest_asked_after < cap_total + fc::milliseconds( 1500 ),
                         "the honest peer was asked " << honest_asked_after.count() / 1000 << " ms after the first withholder" );
    for( const auto& withholder : withholding )
      BOOST_CHECK_EQUAL( times_requested( *withholder, id( 9 ) ), 1u );
  } );
}

/// A peer that sends every block it is asked for late, 4.5 s after the request (past its deadline, before the request
/// timeout), three times a strike's spacing apart (GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC), is never struck and
/// never disconnected: a late copy only keeps it deprioritized, so the other advertiser is asked for each block at the
/// first request's deadline
BOOST_AUTO_TEST_CASE( repeated_late_block_copies_not_struck_test )
{
  const std::vector< block_ptr > chain = generate_chain( 8 );
  const fc::microseconds withheld_for = fc::milliseconds( 4500 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto late = connect_live_peer( "peer sending blocks late", chain );
    auto honest = connect_live_peer( "honest advertiser", chain );
    late->answer_after( fetch_items_message_type, withheld_for );

    fc::time_point last_round = fc::time_point();
    for( uint32_t num = 6; num <= 8; ++num )
    {
      BOOST_TEST_CONTEXT( "block " << num )
      {
        if( last_round != fc::time_point() )
          fc::usleep( last_round + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) - fc::time_point::now() );
        last_round = fc::time_point::now();
        late->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE( wait_until( [&]() { return times_requested( *late, id( num ) ) != 0; }, reply_timeout ) );
        honest->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE_MESSAGE( head_reaches( num ), "head is " << get_block_num() );
        BOOST_CHECK_EQUAL( times_requested( *honest, id( num ) ), 1u );
        // the late copy has come
        fc::usleep( first_request_time( *late, id( num ) ) + withheld_for + fc::milliseconds( 500 ) - fc::time_point::now() );
        const fc::variant_object info = peer_info( *late );
        BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
        BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
      }
    }
    require_kept( *late );
    require_kept( *honest );
    BOOST_CHECK_EQUAL( peer_info( *honest )[ "withholding_strikes" ].as_uint64(), 0u );
  } );
}

/// A peer that delivers the transactions it advertised and now and then answers item_not_available for one (it left
/// its cache) is never disconnected for that: each delivery clears its strikes, so four such misses, a demotion
/// apart, leave it with at most the one since its last delivery
BOOST_AUTO_TEST_CASE( occasional_misses_of_a_delivering_peer_not_disconnected_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto relay = make_peer( "relay missing a transaction now and then" );
    relay->stop_withholding();
    connect_active( *relay );
    fc::time_point last_round = fc::time_point();
    for( int round = 0; round < 4; ++round )
    {
      BOOST_TEST_CONTEXT( "round " << round )
      {
        // demoted for transactions after a miss, it is asked again only once the demotion is over
        if( last_round != fc::time_point() )
          fc::usleep( last_round + fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) - fc::time_point::now() );
        last_round = fc::time_point::now();
        const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                                                "steady " + std::to_string( round ), get_default_expiration() );
        const item_hash_t missed = fc::ripemd160::hash( "missed " + std::to_string( round ) );
        relay->provide( { transaction } );
        relay->advertise( { transaction->get_legacy_transaction_message_hash(), missed } );
        BOOST_REQUIRE( wait_until( [&]() { return relay->was_requested( missed ); }, reply_timeout ) );
        BOOST_REQUIRE( wait_until( [&]() { return relay->was_requested( transaction->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
        fc::usleep( fc::milliseconds( 500 ) );
        BOOST_REQUIRE( !relay->closed() );
        BOOST_CHECK_LE( peer_info( *relay )[ "withholding_strikes" ].as_uint64(), 1u );
      }
    }
    require_kept( *relay );
  } );
}

/// A peer that has the transactions the node asks it for but whose replies to the node are backed up says it is busy
/// (item_busy_message): that is no withholding, so it is neither struck nor demoted, and remains an advertiser. The
/// node asks the other advertiser for the transaction, and asks the busy peer for no more transactions until it
/// delivers one; then it asks it at once, not a demotion (10 s) later. Three rounds of that leave it without a strike.
/// Like any node that answers so, the busy peer defers its replies, so the node keeps several requests outstanding with it.
/// The checks wait on what the peer delivers and what the node receives, not on fixed times, so they hold under load
BOOST_AUTO_TEST_CASE( busy_answers_not_struck_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    const fc::microseconds backlog = fc::seconds( 2 );
    std::mutex busy_mutex;
    std::set< item_hash_t > busy_for;
    // when the peer sent each transaction it delivered
    std::map< item_hash_t, fc::time_point > delivered_at;
    auto busy = make_peer( "peer with replies backed up" );
    busy->hello().understands_item_busy = true;
    busy->hello().defers_transaction_replies = true;
    // of each request, it answers the transactions in busy_for as busy at once, and the rest after the backlog
    busy->on( fetch_items_message_type, [&]( test_peer& self, const message& m )
    {
      const fetch_items_message request = m.as< fetch_items_message >();
      std::vector< item_hash_t > delivered;
      for( const item_hash_t& hash : request.items_to_fetch )
      {
        std::lock_guard< std::mutex > guard( busy_mutex );
        if( request.item_type == trx_message_type && busy_for.count( hash ) )
          self.send( item_busy_message( item_id( trx_message_type, hash ) ) );
        else
          delivered.push_back( hash );
      }
      const message rest( fetch_items_message( request.item_type, delivered ) );
      self.later( backlog, [&self, &busy_mutex, &delivered_at, delivered, rest]()
      {
        {
          std::lock_guard< std::mutex > guard( busy_mutex );
          for( const item_hash_t& hash : delivered )
            delivered_at.emplace( hash, fc::time_point::now() );
        }
        self.answer( rest );
      } );
    } );
    const auto delivery_time = [&]( const item_hash_t& hash ) -> std::optional< fc::time_point >
    {
      std::lock_guard< std::mutex > guard( busy_mutex );
      const auto found = delivered_at.find( hash );
      if( found == delivered_at.end() )
        return std::nullopt;
      return found->second;
    };
    connect_active( *busy );
    auto holder = make_peer( "other advertiser" );
    connect_active( *holder );
    const auto transfer = [&]( const std::string& memo )
    {
      return build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), memo, get_default_expiration() );
    };

    for( int round = 0; round < 3; ++round )
    {
      BOOST_TEST_CONTEXT( "round " << round )
      {
        const full_transaction_ptr backlogged = transfer( "backlogged " + std::to_string( round ) );
        const full_transaction_ptr refused = transfer( "refused " + std::to_string( round ) );
        const full_transaction_ptr next = transfer( "next " + std::to_string( round ) );
        const item_hash_t backlogged_hash = backlogged->get_legacy_transaction_message_hash();
        const item_hash_t refused_hash = refused->get_legacy_transaction_message_hash();
        const item_hash_t next_hash = next->get_legacy_transaction_message_hash();
        {
          std::lock_guard< std::mutex > guard( busy_mutex );
          busy_for.insert( refused_hash );
        }
        busy->provide( { backlogged, refused, next } );
        holder->provide( { refused } );
        busy->advertise( { backlogged_hash } );
        BOOST_REQUIRE( wait_until( [&]() { return times_requested( *busy, backlogged_hash ) != 0; }, reply_timeout ) );
        busy->advertise( { refused_hash } );
        BOOST_REQUIRE( wait_until( [&]() { return times_requested( *busy, refused_hash ) != 0; }, reply_timeout ) );
        holder->advertise( { refused_hash } );
        BOOST_REQUIRE( wait_until( [&]() { return holder->was_requested( refused_hash ); }, reply_timeout ) );
        busy->advertise( { next_hash } );
        BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return times_requested( *busy, next_hash ) != 0; }, backlog + reply_timeout ),
                               "the busy peer was not asked for a transaction only it advertised" );
        const std::optional< fc::time_point > backlog_delivered = delivery_time( backlogged_hash );
        BOOST_REQUIRE( backlog_delivered );
        const fc::time_point next_requested = first_request_time( *busy, next_hash );
        // while its backlog lasts it is not asked for a transaction only it advertised
        BOOST_CHECK( next_requested >= *backlog_delivered );
        // once it delivers, it is asked at once, not a demotion later
        BOOST_CHECK_LT( ( next_requested - *backlog_delivered ).count(),
                        fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC / 2 ).count() );
        // its answer to that request drains its backlog
        BOOST_REQUIRE( wait_until( [&]()
        {
          if( !delivery_time( next_hash ) )
            return false;
          bool received = false;
          db->with_read_lock( [&]() { received = db->is_known_transaction( next->get_transaction_id() ); } );
          return received && !peer_info( *busy )[ "transaction_replies_backlogged" ].as_bool();
        }, backlog + reply_timeout ) );
        const fc::variant_object info = peer_info( *busy );
        BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
        BOOST_CHECK( !info[ "transaction_replies_backlogged" ].as_bool() );
        BOOST_CHECK_EQUAL( times_requested( *busy, refused_hash ), 1u );
      }
    }
    require_kept( *busy );
  } );
}

/// A peer that asks the node for transactions and stops reading the replies, which understands item_busy_message
/// (GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY), is told the node is busy for those over its reply budget
/// (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER), not that it doesn't have them: that would count against
/// the node as withholding. It asks one request at a time until the node refused some, so the busy answers stay well
/// inside the send queue's limit whatever the sockets hold, and the connection is kept. Every request is answered,
/// with a transaction or as busy, once it reads again
BOOST_AUTO_TEST_CASE( busy_answered_to_a_reader_that_stops_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto source = make_peer( "source" );
    connect_in_sync( *source );
    auto reader = make_peer( "peer that stops reading" );
    reader->hello().understands_item_busy = true;
    connect_in_sync( *reader );

    // large transactions, asked for again and again, until replies over the budget (and what the send queue and the
    // sockets hold) are refused
    const size_t transaction_count = 50;
    const size_t max_requests = 1000;
    std::vector< full_transaction_ptr > transactions;
    std::vector< item_hash_t > hashes;
    for( size_t i = 0; i < transaction_count; ++i )
    {
      const std::string memo = "large " + std::to_string( i ) + " ";
      transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                              memo + std::string( HIVE_MAX_MEMO_SIZE - 1 - memo.size(), 'x' ), get_default_expiration() ) );
      hashes.push_back( transactions.back()->get_legacy_transaction_message_hash() );
    }
    source->provide( transactions );
    source->advertise( hashes );
    BOOST_REQUIRE( wait_until( [&]()
    {
      return std::all_of( hashes.begin(), hashes.end(), [&]( const item_hash_t& hash ) { return reader->was_advertised( hash ); } );
    }, fc::seconds( 30 ) ) );

    std::atomic< bool > reads = false;
    BOOST_SCOPE_EXIT( &reads ) { reads = true; } BOOST_SCOPE_EXIT_END
    reader->on( trx_message_type, [&reads]( test_peer&, const message& )
    {
      while( !reads )
        fc::usleep( fc::milliseconds( 20 ) );
    } );
    const message request{ fetch_items_message( trx_message_type, hashes ) };
    const auto refused = [&]() { return peer_info( *reader )[ "transaction_replies_refused" ].as_uint64(); };
    size_t requests = 0;
    while( refused() == 0 && requests < max_requests )
    {
      const uint64_t received_before = peer_info( *reader )[ "bytesrecv" ].as_uint64();
      reader->send( request );
      ++requests;
      BOOST_REQUIRE( wait_until( [&]()
      {
        return peer_info( *reader )[ "bytesrecv" ].as_uint64() >= received_before + sizeof( message_header ) + request.size;
      }, reply_timeout ) );
    }
    const uint64_t busy_answers = refused();
    BOOST_REQUIRE_MESSAGE( busy_answers > 0, "nothing refused after " << requests << " requests" );
    // each counts GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES beside its item_id, beside the replies queued to their budget
    BOOST_REQUIRE_LT( busy_answers * ( GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES + sizeof( item_id ) ),
                      uint64_t( GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES - GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES ) );
    fc::usleep( quiet_period );
    BOOST_REQUIRE( !reader->closed() );
    reads = true;

    const size_t answers = transaction_count * requests;
    BOOST_REQUIRE_MESSAGE( wait_until( [&]()
    {
      return reader->count( trx_message_type ) + reader->count( item_busy_message_type ) >= answers;
    }, fc::seconds( 60 ) ), reader->count( trx_message_type ) << " transactions and " << reader->count( item_busy_message_type )
                            << " busy answers of " << answers );
    BOOST_CHECK_EQUAL( reader->count( item_busy_message_type ), busy_answers );
    BOOST_CHECK_EQUAL( reader->count( trx_message_type ), answers - busy_answers );
    BOOST_CHECK_GE( reader->count( trx_message_type ), size_t( GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER ) );
    BOOST_CHECK_EQUAL( reader->count( item_not_available_message_type ), 0u );
    require_kept( *reader );
  } );
}

/// (T) A peer that sends a block it was asked for a few bytes at a time, so slowly that it would take about 24 s, has
/// its bytes come more often than the request timeout (active_ignored_request_timeout, 6 s), so the request outlives
/// that timeout, but no longer than the ceiling (GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING, 12 s):
/// then it times out and the peer is disconnected. The block itself is asked of the next advertiser at 1 s
BOOST_AUTO_TEST_CASE( dripping_block_peer_times_out_at_the_ceiling_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds drip_time = fc::seconds( 24 );
  const fc::microseconds timeout = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    throttling_relay link( peer_thread, node_endpoint() );
    auto dripper = connect_proven_peer_through( link, "peer dripping blocks", chain, 6 );
    auto honest = connect_live_peer( "honest advertiser", chain );

    const message delivery{ block_message( chain[ 6 ] ) };
    // its bytes come more often than the timeout, so arrival alone would keep the request alive
    BOOST_REQUIRE_LT( drip_time.count() / int64_t( ( sizeof( message_header ) + delivery.size + 15 ) / 16 ), timeout.count() / 2 );
    stream_through( link, chain[ 6 ], drip_time );
    dripper->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *dripper, id( 7 ) ) != 0; }, reply_timeout ) );
    honest->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );

    const fc::time_point asked = first_request_time( *dripper, id( 7 ) );
    const fc::microseconds honest_asked_after = first_request_time( *honest, id( 7 ) ) - asked;
    BOOST_CHECK_MESSAGE( honest_asked_after < fc::seconds( 2 ),
                         "the honest peer was asked " << honest_asked_after.count() / 1000 << " ms after the dripping one" );
    const fc::microseconds ceiling( timeout.count() * GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING );
    BOOST_REQUIRE_MESSAGE( dripper->wait_closed( ceiling + fc::seconds( 5 ) ), "the node kept the dripping peer" );
    const fc::microseconds closed_after = fc::time_point::now() - asked;
    BOOST_CHECK_GE( closed_after.count(), ( ceiling - fc::milliseconds( 100 ) ).count() );
    BOOST_CHECK_MESSAGE( closed_after < ceiling + fc::milliseconds( 2500 ),
                         "the dripping peer was disconnected " << closed_after.count() / 1000 << " ms after the request" );
    require_kept( *honest );
  } );
}

/// Three peers that stream a block to finish within the 12 s ceiling, about 10 s after their requests, asked for it first, hold it only for their
/// deadlines in a row, 0.4 + 1 + 2 s, as silent withholders do: the honest advertiser is asked 6 s after the first
/// request, once the first one's request, 6 s old by then, no longer takes one of the three places a block's requests
/// may hold. Their copies come past their deadlines: each is deprioritized, with no strike
BOOST_AUTO_TEST_CASE( colluding_block_streamers_rerequested_within_cap_test )
{
  const std::vector< block_ptr > chain = generate_chain( 9 );
  const fc::microseconds stream_time = fc::seconds( 10 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so all are asked before the honest peer, which never did
    std::vector< std::unique_ptr< throttling_relay > > links;
    std::vector< std::unique_ptr< test_peer > > streamers;
    for( uint32_t i = 0; i < 3; ++i )
    {
      links.push_back( std::make_unique< throttling_relay >( peer_thread, node_endpoint() ) );
      streamers.push_back( connect_proven_peer_through( *links.back(), "streamer " + std::to_string( i ), chain, 6 + i ) );
    }
    auto honest = connect_live_peer( "honest advertiser", chain );
    for( const auto& link : links )
      stream_through( *link, chain[ 8 ], stream_time );

    streamers.front()->advertise( block_message_type, { id( 9 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *streamers.front(), id( 9 ) ) != 0; }, reply_timeout ) );
    for( size_t i = 1; i < streamers.size(); ++i )
      streamers[ i ]->advertise( block_message_type, { id( 9 ) } );
    honest->advertise( block_message_type, { id( 9 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 9 ), "head is " << get_block_num() );

    const fc::time_point first_asked = first_request_time( *streamers.front(), id( 9 ) );
    const fc::microseconds cap_total = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
    const fc::microseconds honest_asked_after = first_request_time( *honest, id( 9 ) ) - first_asked;
    BOOST_CHECK_GE( honest_asked_after.count(), ( cap_total - fc::milliseconds( 100 ) ).count() );
    BOOST_CHECK_MESSAGE( honest_asked_after < cap_total + fc::milliseconds( 1500 ),
                         "the honest peer was asked " << honest_asked_after.count() / 1000 << " ms after the first streamer" );
    for( const auto& streamer : streamers )
      BOOST_CHECK_EQUAL( times_requested( *streamer, id( 9 ) ), 1u );

    // all three copies have come
    fc::usleep( first_request_time( *streamers.back(), id( 9 ) ) + stream_time + fc::seconds( 2 ) - fc::time_point::now() );
    for( size_t i = 0; i < links.size(); ++i )
    {
      BOOST_TEST_CONTEXT( "streamer " << i )
      {
        const fc::variant_object info = peer_info( links[ i ]->node_side_endpoint() );
        BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
        BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
      }
    }
    BOOST_CHECK_EQUAL( peer_info( *honest )[ "withholding_strikes" ].as_uint64(), 0u );
  } );
}

/// (T) Four peers asked for a block before the honest advertiser each send it a few bytes at a time, so slowly that
/// their requests stay alive up to the ceiling (GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING timeouts, 20 s
/// with a 10 s request timeout) without completing. The first three are asked 0, 0.4 and 1.4 s after the first request
/// (deadlines 0.4, 1 and 2 s), then the block waits at the cap of three requests until the first one is 10 s old, and
/// the fourth is asked with the deadline that the two requests younger than the timeout give it, 2 s: the honest
/// advertiser is asked 12 s after the first request. A request older than the timeout counts towards no deadline, so
/// the fourth one's is not 4 s, which would have the honest peer asked at 14 s
BOOST_AUTO_TEST_CASE( block_rerequest_deadlines_count_young_requests_test )
{
  const std::vector< block_ptr > chain = generate_chain( 10 );
  const fc::microseconds timeout = fc::seconds( 10 );
  const fc::microseconds drip_time = fc::seconds( 48 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ) );
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so all are asked before the honest peer, which never did
    std::vector< std::unique_ptr< throttling_relay > > links;
    std::vector< std::unique_ptr< test_peer > > drippers;
    for( uint32_t i = 0; i < 4; ++i )
    {
      links.push_back( std::make_unique< throttling_relay >( peer_thread, node_endpoint() ) );
      drippers.push_back( connect_proven_peer_through( *links.back(), "peer dripping blocks " + std::to_string( i ), chain, 6 + i ) );
    }
    auto honest = connect_live_peer( "honest advertiser", chain );
    const message delivery{ block_message( chain[ 9 ] ) };
    // their bytes come more often than the timeout, so arrival alone keeps each request alive up to the ceiling
    BOOST_REQUIRE_LT( drip_time.count() / int64_t( ( sizeof( message_header ) + delivery.size + 15 ) / 16 ), timeout.count() / 2 );
    for( const auto& link : links )
      stream_through( *link, chain[ 9 ], drip_time );

    drippers.front()->advertise( block_message_type, { id( 10 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *drippers.front(), id( 10 ) ) != 0; }, reply_timeout ) );
    for( size_t i = 1; i < drippers.size(); ++i )
      drippers[ i ]->advertise( block_message_type, { id( 10 ) } );
    honest->advertise( block_message_type, { id( 10 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 10, fc::seconds( 30 ) ), "head is " << get_block_num() );

    const fc::time_point first_asked = first_request_time( *drippers.front(), id( 10 ) );
    const fc::microseconds expected = timeout + fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS * 2 );
    const fc::microseconds honest_asked_after = first_request_time( *honest, id( 10 ) ) - first_asked;
    BOOST_CHECK_GE( honest_asked_after.count(), ( expected - fc::milliseconds( 100 ) ).count() );
    BOOST_CHECK_MESSAGE( honest_asked_after < expected + fc::milliseconds( 2000 ),
                         "the honest peer was asked " << honest_asked_after.count() / 1000 << " ms after the first dripping peer" );
    for( const auto& dripper : drippers )
      BOOST_CHECK_EQUAL( times_requested( *dripper, id( 10 ) ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *honest, id( 10 ) ), 1u );
  } );
}

/// A block request that waits in the node's own send queue, behind replies to a peer that stopped reading, is overdue
/// GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS after it was made, not at the first request's shorter deadline, which runs
/// from when a request is written: the other advertiser is asked then, and delivers the block, while the peer that
/// doesn't read is deprioritized for blocks but kept. Once it reads again it gets the request and sends the block. Block
/// requests are not timed out here (a long active_ignored_request_timeout)
BOOST_AUTO_TEST_CASE( block_request_to_peer_not_reading_asked_elsewhere_test )
{
  const uint32_t synced = 300;
  const std::vector< block_ptr > chain = generate_chain( synced + 1 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( fc::seconds( 120 ).count() ) );
  run( [&]()
  {
    sync_node( chain, synced );
    const item_hash_t id( chain[ synced ]->get_block_id() );
    auto stalled = make_peer( "peer that stops reading" );
    stalled->provide_blocks( chain );
    connect_active( *stalled );
    auto other = connect_live_peer( "other advertiser", chain );
    BOOST_REQUIRE( wait_until( [&]() { return node_lists( *stalled ); }, reply_timeout ) );

    std::atomic< bool > reads = false;
    BOOST_SCOPE_EXIT( &reads ) { reads = true; } BOOST_SCOPE_EXIT_END
    stalled->on( blockchain_item_ids_inventory_message_type, [&reads]( test_peer&, const message& )
    {
      while( !reads )
        fc::usleep( fc::milliseconds( 20 ) );
    } );
    const auto bytes_sent_to = [&]( const test_peer& peer ) { return peer_info( peer )[ "bytessent" ].as_uint64(); };
    // it asks for the ids of all the blocks (6 kB a reply) until the node has written nothing to it for half a second
    const fetch_blockchain_item_ids_message ids_request( block_message_type, {} );
    uint64_t last_sent = 0;
    int unchanged = 0;
    const fc::time_point fill_deadline = fc::time_point::now() + fc::seconds( 30 );
    while( unchanged < 5 && fc::time_point::now() < fill_deadline )
    {
      for( int i = 0; i < 10; ++i )
        stalled->send( ids_request );
      fc::usleep( fc::milliseconds( 100 ) );
      const uint64_t sent = bytes_sent_to( *stalled );
      unchanged = sent == last_sent ? unchanged + 1 : 0;
      last_sent = sent;
    }
    BOOST_REQUIRE_MESSAGE( unchanged >= 5, "the node kept writing to a peer that doesn't read" );

    const fc::time_point advertised = fc::time_point::now();
    stalled->advertise( block_message_type, { id } );
    // asked at once (no peer that delivered a block is connected), its request waits behind the replies
    fc::usleep( fc::milliseconds( 300 ) );
    other->advertise( block_message_type, { id } );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + 1 ), "head is " << get_block_num() );
    BOOST_CHECK_EQUAL( times_requested( *other, id ), 1u );
    const fc::microseconds asked_after = first_request_time( *other, id ) - advertised;
    BOOST_CHECK_GE( asked_after.count(), fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS - 100 ).count() );
    BOOST_CHECK_MESSAGE( asked_after < fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS + 1500 ),
                         "the other advertiser was asked " << asked_after.count() / 1000 << " ms after the block was advertised" );
    BOOST_REQUIRE( !stalled->closed() );
    BOOST_CHECK( peer_info( *stalled )[ "block_fetching_deprioritized" ].as_bool() );

    reads = true;
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *stalled, id ) != 0; }, reply_timeout ) );
    BOOST_CHECK_EQUAL( times_requested( *stalled, id ), 1u );
    require_kept( *stalled );
    require_kept( *other );
  } );
}

/// An honest peer on the node's own slow download link (its bytes coming steadily for 2 s, as a 2 MiB block's do over
/// 10 Mbit/s) asked for a block first: its copy is still arriving at the first request's deadline, 0.4 s, at a rate that
/// completes it well within the request timeout, so the node waits for it rather than asking the other advertiser,
/// which is never asked
BOOST_AUTO_TEST_CASE( slow_copy_still_arriving_fetched_once_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds download_time = fc::seconds( 2 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    throttling_relay link( peer_thread, node_endpoint() );
    auto slow = connect_proven_peer_through( link, "peer on the node's slow link", chain, 6 );
    auto other = connect_live_peer( "other advertiser", chain );

    stream_through( link, chain[ 6 ], download_time );
    slow->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *slow, id( 7 ) ) != 0; }, reply_timeout ) );
    other->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );

    const fc::microseconds took = fc::time_point::now() - first_request_time( *slow, id( 7 ) );
    BOOST_REQUIRE_GT( took.count(), fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS + 500 ).count() );
    BOOST_CHECK_EQUAL( times_requested( *slow, id( 7 ) ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *other, id( 7 ) ), 0u );
    BOOST_CHECK_EQUAL( peer_info( link.node_side_endpoint() )[ "withholding_strikes" ].as_uint64(), 0u );
    require_kept( *slow );
    require_kept( *other );
  } );
}

/// A peer on the node's slow link asked for two blocks in one request sends the first slowly (its bytes coming over 4 s):
/// that copy holds the first block only, so the second is asked of the other advertiser at its first deadline, 0.4 s,
/// while the first is still arriving, not once the copy of the first is complete
BOOST_AUTO_TEST_CASE( block_arriving_holds_only_the_first_written_request_test )
{
  const std::vector< block_ptr > chain = generate_chain( 8 );
  const fc::microseconds download_time = fc::seconds( 4 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    throttling_relay link( peer_thread, node_endpoint() );
    auto slow = connect_proven_peer_through( link, "peer on the node's slow link", chain, 6 );
    auto other = connect_live_peer( "other advertiser", chain );

    stream_through( link, chain[ 6 ], download_time );
    slow->advertise( block_message_type, { id( 7 ), id( 8 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *slow, id( 7 ) ) != 0 && times_requested( *slow, id( 8 ) ) != 0; },
                               reply_timeout ) );
    BOOST_REQUIRE( first_request_time( *slow, id( 7 ) ) == first_request_time( *slow, id( 8 ) ) );
    other->advertise( block_message_type, { id( 8 ) } );
    const fc::time_point asked = first_request_time( *slow, id( 8 ) );
    BOOST_CHECK_MESSAGE( wait_until( [&]() { return times_requested( *other, id( 8 ) ) != 0; },
                                     fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS + 1500 ) ),
                         "block 8 was not asked of the other advertiser while block 7 was arriving" );
    if( times_requested( *other, id( 8 ) ) != 0 )
      BOOST_CHECK_LT( ( first_request_time( *other, id( 8 ) ) - asked ).count(), download_time.count() / 2 );
    BOOST_CHECK_EQUAL( get_block_num(), 6u );
    BOOST_CHECK_EQUAL( times_requested( *other, id( 7 ) ), 0u );
  } );
}

/// A proven peer that advertises every block first and holds each one it is asked for 0.875 s delays a block only to
/// the first request's deadline (GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS): the proven peer that advertised it next
/// and answers at once is asked then. The held copy comes late while the other peer had the block, so the holding peer
/// is deprioritized and a slow source (its block_delivery_ms above the deadline): it is no longer asked first, and the
/// later blocks come from the other peer at once. Neither is struck or disconnected
BOOST_AUTO_TEST_CASE( holding_first_block_source_replaced_test )
{
  const std::vector< block_ptr > chain = generate_chain( 11 );
  const fc::microseconds held_for = fc::milliseconds( 875 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so both are proven sources
    auto holding = connect_live_peer( "first advertiser holding every block", chain );
    holding->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto prompt = connect_live_peer( "second advertiser answering at once", chain );
    prompt->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    holding->answer_after( fetch_items_message_type, held_for );

    for( uint32_t num = 8; num <= 11; ++num )
    {
      BOOST_TEST_CONTEXT( "block " << num )
      {
        const fc::time_point advertised = fc::time_point::now();
        holding->advertise( block_message_type, { id( num ) } );
        fc::usleep( fc::milliseconds( 50 ) );
        prompt->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE_MESSAGE( head_reaches( num ), "head is " << get_block_num() );
        const fc::microseconds took = fc::time_point::now() - advertised;
        BOOST_CHECK_MESSAGE( took < fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS + 350 ),
                             "the block arrived " << took.count() / 1000 << " ms after it was first advertised" );
        BOOST_CHECK_EQUAL( times_requested( *prompt, id( num ) ), 1u );
        if( num > 8 )
          BOOST_CHECK_EQUAL( times_requested( *holding, id( num ) ), 0u );
        // a held copy has come
        fc::usleep( held_for + fc::milliseconds( 300 ) );
      }
    }
    const fc::variant_object info = peer_info( *holding );
    BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
    BOOST_CHECK_GT( info[ "block_delivery_ms" ].as_int64(), int64_t( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS ) );
    BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
    const fc::variant_object prompt_info = peer_info( *prompt );
    BOOST_CHECK_LT( prompt_info[ "block_delivery_ms" ].as_int64(), int64_t( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS ) );
    BOOST_CHECK( !prompt_info[ "block_fetching_deprioritized" ].as_bool() );
    require_kept( *holding );
    require_kept( *prompt );
  } );
}

/// A proven peer that advertises every block first and holds each one it is asked for 0.35 s, just under the first
/// request's deadline, is never late; but once its delivery time is measured next to that of a proven peer answering in
/// 20 ms, it is a slow source (GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR): the node waits up to
/// GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS for the fast peer, which advertises each block 50 ms after the holding one,
/// and asks it instead. From then on each block comes within the fast peer's time plus that wait, and the holding peer is
/// asked for none. Neither is deprioritized, struck or disconnected
BOOST_AUTO_TEST_CASE( slow_first_block_advertiser_asked_after_a_faster_one_test )
{
  const std::vector< block_ptr > chain = generate_chain( 13 );
  const fc::microseconds held_for = fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS - 50 );
  const fc::microseconds answers_in = fc::milliseconds( 20 );
  const fc::microseconds advertised_later = fc::milliseconds( 50 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so both are proven sources
    auto holding = connect_live_peer( "first advertiser holding every block just under the deadline", chain );
    holding->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto fast = connect_live_peer( "second advertiser answering in 20 ms", chain );
    fast->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    holding->answer_after( fetch_items_message_type, held_for );

    // the fast peer's time is measured: the holding peer advertises the block while its copy is on the way
    measure_block_delivery( *fast, answers_in, *holding, chain[ 7 ] );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    fast->answer_after( fetch_items_message_type, answers_in );
    BOOST_REQUIRE_EQUAL( times_requested( *holding, id( 8 ) ), 0u );

    for( uint32_t num = 9; num <= 13; ++num )
    {
      BOOST_TEST_CONTEXT( "block " << num )
      {
        const fc::time_point advertised = fc::time_point::now();
        holding->advertise( block_message_type, { id( num ) } );
        fc::usleep( advertised_later );
        fast->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE_MESSAGE( head_reaches( num ), "head is " << get_block_num() );
        const fc::microseconds took = fc::time_point::now() - advertised;
        // the first one measures the holding peer, which the node knows nothing slow of yet
        if( num == 9 )
          BOOST_REQUIRE_EQUAL( times_requested( *holding, id( num ) ), 1u );
        else
        {
          BOOST_CHECK_EQUAL( times_requested( *holding, id( num ) ), 0u );
          BOOST_CHECK_EQUAL( times_requested( *fast, id( num ) ), 1u );
          BOOST_CHECK_MESSAGE( took < fc::milliseconds( GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS ) + answers_in + fc::milliseconds( 150 ),
                               "the block arrived " << took.count() / 1000 << " ms after it was first advertised" );
        }
        // a held copy has come
        fc::usleep( held_for + fc::milliseconds( 100 ) );
      }
    }
    const fc::variant_object info = peer_info( *holding );
    const fc::variant_object fast_info = peer_info( *fast );
    BOOST_CHECK_GT( info[ "block_delivery_ms" ].as_int64(),
                    GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR * fast_info[ "block_delivery_ms" ].as_int64() + GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS );
    for( const fc::variant_object& peer : { info, fast_info } )
    {
      BOOST_CHECK( !peer[ "block_fetching_deprioritized" ].as_bool() );
      BOOST_CHECK_EQUAL( peer[ "withholding_strikes" ].as_uint64(), 0u );
    }
    require_kept( *holding );
    require_kept( *fast );
  } );
}

/// A proven peer measured answering in 2 ms that advertises each block only once the node has it, from another peer
/// measured slow next to it, sets the measure of slow sources until it let GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS pass
/// GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES blocks in a row: the node waits for it that many blocks, then asks the
/// first advertiser at once. Neither is deprioritized, struck or disconnected
BOOST_AUTO_TEST_CASE( fast_block_source_that_never_advertises_first_stops_delaying_blocks_test )
{
  const uint32_t measured_from = 10;
  const uint32_t last = measured_from + GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES + 2;
  const std::vector< block_ptr > chain = generate_chain( last );
  const fc::microseconds wait = fc::milliseconds( GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so both are proven sources
    auto remote = connect_live_peer( "first advertiser answering in 150 ms", chain );
    remote->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto lan = connect_live_peer( "peer answering in 2 ms that advertises blocks last", chain );
    lan->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    const fc::microseconds remote_answers_in = fc::milliseconds( 150 );
    remote->answer_after( fetch_items_message_type, remote_answers_in );

    // each is measured: the other advertises the block while its copy is on the way
    measure_block_delivery( *lan, fc::milliseconds( 20 ), *remote, chain[ 7 ] );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    lan->answer_after( fetch_items_message_type, fc::milliseconds( 20 ) );
    measure_block_delivery( *remote, remote_answers_in, *lan, chain[ 8 ] );
    BOOST_REQUIRE_MESSAGE( head_reaches( 9 ), "head is " << get_block_num() );
    remote->answer_after( fetch_items_message_type, remote_answers_in );
    lan->answer_after( fetch_items_message_type, fc::milliseconds( 2 ) );
    BOOST_REQUIRE_GT( peer_info( *remote )[ "block_delivery_ms" ].as_int64(),
                      GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR * peer_info( *lan )[ "block_delivery_ms" ].as_int64() + GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS );

    for( uint32_t num = measured_from; num <= last; ++num )
    {
      BOOST_TEST_CONTEXT( "block " << num )
      {
        const fc::time_point advertised = fc::time_point::now();
        remote->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE_MESSAGE( head_reaches( num ), "head is " << get_block_num() );
        lan->advertise( block_message_type, { id( num ) } );
        const fc::microseconds asked_after = first_request_time( *remote, id( num ) ) - advertised;
        if( num < measured_from + GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES )
          BOOST_CHECK_GE( asked_after.count(), ( wait - fc::milliseconds( 20 ) ).count() );
        else
          BOOST_CHECK_MESSAGE( asked_after < fc::microseconds( wait.count() / 2 ),
                               "the first advertiser was asked " << asked_after.count() / 1000 << " ms after it advertised the block" );
        BOOST_CHECK_EQUAL( times_requested( *lan, id( num ) ), 0u );
      }
    }
    for( const test_peer* peer : { remote.get(), lan.get() } )
    {
      const fc::variant_object info = peer_info( *peer );
      BOOST_CHECK( !info[ "block_fetching_deprioritized" ].as_bool() );
      BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
      require_kept( *peer );
    }
  } );
}

/// On a slow link every copy of a block comes past its request's deadline: the first source asked is deprioritized at
/// the first request's deadline, and the one asked then by its copy coming past the second's, after the first copy.
/// With no proven peer connected that is not deprioritized, a block is asked of its first advertiser at once, not after
/// GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS. Neither is struck or disconnected
BOOST_AUTO_TEST_CASE( block_asked_at_once_while_every_proven_source_is_deprioritized_test )
{
  const std::vector< block_ptr > chain = generate_chain( 10 );
  const fc::microseconds answers_in = fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS + 100 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    // each delivers a block, so both are proven sources
    auto first = connect_live_peer( "first advertiser on a slow link", chain );
    first->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto second = connect_live_peer( "second advertiser on a slow link", chain );
    second->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    first->answer_after( fetch_items_message_type, answers_in );
    second->answer_after( fetch_items_message_type, answers_in );
    const auto deprioritized = [&]( const test_peer& peer ) { return peer_info( peer )[ "block_fetching_deprioritized" ].as_bool(); };

    first->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *first, id( 8 ) ) != 0; }, reply_timeout ) );
    second->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    BOOST_REQUIRE_EQUAL( times_requested( *second, id( 8 ) ), 1u );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return deprioritized( *first ) && deprioritized( *second ); }, answers_in + fc::seconds( 2 ) ),
                           "the sources were not both deprioritized" );

    for( uint32_t num = 9; num <= 10; ++num )
    {
      BOOST_TEST_CONTEXT( "block " << num )
      {
        const fc::time_point advertised = fc::time_point::now();
        first->advertise( block_message_type, { id( num ) } );
        fc::usleep( fc::milliseconds( 20 ) );
        second->advertise( block_message_type, { id( num ) } );
        BOOST_REQUIRE_MESSAGE( head_reaches( num ), "head is " << get_block_num() );
        BOOST_CHECK_EQUAL( times_requested( *first, id( num ) ), 1u );
        fc::time_point asked = first_request_time( *first, id( num ) );
        if( times_requested( *second, id( num ) ) != 0 )
          asked = std::min( asked, first_request_time( *second, id( num ) ) );
        const fc::microseconds asked_after = asked - advertised;
        BOOST_CHECK_MESSAGE( asked_after < fc::milliseconds( GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS / 2 ),
                             "the block was first asked for " << asked_after.count() / 1000 << " ms after it was advertised" );
        // the later copy has come
        BOOST_REQUIRE( wait_until( [&]() { return deprioritized( *first ) && deprioritized( *second ); }, answers_in + fc::seconds( 2 ) ) );
        fc::usleep( answers_in );
      }
    }
    for( const test_peer* peer : { first.get(), second.get() } )
    {
      BOOST_CHECK_EQUAL( peer_info( *peer )[ "withholding_strikes" ].as_uint64(), 0u );
      require_kept( *peer );
    }
  } );
}

/// When the first source asked for a block keeps the node waiting past the first request's deadline, of the other
/// advertisers a proven peer whose delivery time is measured and fast is asked, not a proven one that delivered a block
/// only it advertised and so is unmeasured, although that one advertised the block first
BOOST_AUTO_TEST_CASE( unmeasured_block_source_ranked_after_a_measured_fast_one_test )
{
  const std::vector< block_ptr > chain = generate_chain( 10 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto withholding = connect_live_peer( "first advertiser that withholds the block", chain );
    withholding->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto fast = connect_live_peer( "peer measured fast", chain );
    fast->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    // measured: another peer advertises the block while its copy is on the way. The copy is held until the node
    // answered a request sent after that advertisement on the same connection, so it has the advertisement by then
    fast->ignore( fetch_items_message_type );
    fast->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *fast, id( 8 ) ) != 0; }, reply_timeout ) );
    withholding->advertise( block_message_type, { id( 8 ) } );
    request< current_time_reply_message >( *withholding, current_time_request_message( fc::time_point::now() ) );
    fast->send( block_message( chain[ 7 ] ) );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    fast->answer_after( fetch_items_message_type, fc::milliseconds( 20 ) );
    auto unmeasured = connect_live_peer( "proven peer not measured", chain );
    unmeasured->advertise( block_message_type, { id( 9 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 9 ), "head is " << get_block_num() );
    const fc::variant_object fast_info = peer_info( *fast );
    const fc::variant_object unmeasured_info = peer_info( *unmeasured );
    BOOST_REQUIRE( fast_info.find( "block_delivery_ms" ) != fast_info.end() );
    BOOST_REQUIRE( unmeasured_info.find( "block_delivery_ms" ) == unmeasured_info.end() );

    withholding->ignore( fetch_items_message_type );
    withholding->advertise( block_message_type, { id( 10 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *withholding, id( 10 ) ) != 0; }, reply_timeout ) );
    unmeasured->advertise( block_message_type, { id( 10 ) } );
    fast->advertise( block_message_type, { id( 10 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 10 ), "head is " << get_block_num() );
    BOOST_CHECK_EQUAL( times_requested( *fast, id( 10 ) ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *unmeasured, id( 10 ) ), 0u );
    require_kept( *unmeasured );
  } );
}

/// A proven peer asked for a block first that delivers it 0.6 s after the request, past the first request's deadline:
/// at the deadline the other advertiser, which answers in 0.7 s, is asked and the first peer is deprioritized. The late
/// copy is the first to come and is pushed, but it lifts no demotion: the peer stays deprioritized, and is neither struck
/// nor disconnected
BOOST_AUTO_TEST_CASE( late_first_block_copy_keeps_its_source_deprioritized_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds first_answers_in = fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS + 200 );
  const fc::microseconds other_answers_in = fc::milliseconds( 700 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    auto late = connect_live_peer( "first source answering past its deadline", chain );
    late->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6 ), "head is " << get_block_num() );
    auto other = connect_live_peer( "other advertiser answering slower still", chain );
    late->answer_after( fetch_items_message_type, first_answers_in );
    other->answer_after( fetch_items_message_type, other_answers_in );

    late->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *late, id( 7 ) ) != 0; }, reply_timeout ) );
    other->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_REQUIRE_EQUAL( times_requested( *other, id( 7 ) ), 1u );
    const fc::time_point late_asked = first_request_time( *late, id( 7 ) );
    BOOST_REQUIRE_LT( ( fc::time_point::now() - late_asked ).count(),
                      ( first_request_time( *other, id( 7 ) ) - late_asked + other_answers_in ).count() );
    BOOST_CHECK( peer_info( *late )[ "block_fetching_deprioritized" ].as_bool() );

    // the other copy has come too
    fc::usleep( first_request_time( *other, id( 7 ) ) + other_answers_in + fc::milliseconds( 300 ) - fc::time_point::now() );
    const fc::variant_object info = peer_info( *late );
    BOOST_CHECK( info[ "block_fetching_deprioritized" ].as_bool() );
    BOOST_CHECK_EQUAL( info[ "withholding_strikes" ].as_uint64(), 0u );
    BOOST_CHECK_EQUAL( peer_info( *other )[ "withholding_strikes" ].as_uint64(), 0u );
    require_kept( *late );
    require_kept( *other );
  } );
}

/// A proven peer on the node's slow link whose copy of a block stops arriving three quarters of the way: the copy
/// holds the block past the first request's deadline while its bytes come, and once none came for
/// GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS the other advertiser is asked and delivers it, well before the stalled
/// copy's mean rate would release the block (about 5 s after the request)
BOOST_AUTO_TEST_CASE( stalled_block_transfer_rerequested_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const fc::microseconds download_time = fc::seconds( 2 );
  const fc::microseconds stalls_after = fc::milliseconds( 1500 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };
    throttling_relay link( peer_thread, node_endpoint() );
    auto slow = connect_proven_peer_through( link, "peer whose transfer stalls", chain, 6 );
    auto other = connect_live_peer( "other advertiser", chain );

    stream_through( link, chain[ 6 ], download_time );
    slow->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *slow, id( 7 ) ) != 0; }, reply_timeout ) );
    other->advertise( block_message_type, { id( 7 ) } );
    const fc::time_point asked = first_request_time( *slow, id( 7 ) );
    fc::usleep( asked + stalls_after - fc::time_point::now() );
    BOOST_REQUIRE_EQUAL( times_requested( *other, id( 7 ) ), 0u );
    link.throttle( 16, fc::seconds( 60 ) );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );

    BOOST_CHECK_EQUAL( times_requested( *other, id( 7 ) ), 1u );
    const fc::microseconds other_asked_after = first_request_time( *other, id( 7 ) ) - asked;
    BOOST_CHECK_GE( other_asked_after.count(), ( stalls_after + fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS - 200 ) ).count() );
    BOOST_CHECK_MESSAGE( other_asked_after < stalls_after + fc::milliseconds( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS + 1000 ),
                         "the other advertiser was asked " << other_asked_after.count() / 1000 << " ms after the stalled peer" );
  } );
}

/// A busy answer (item_busy_message) from a peer that doesn't defer its replies (no
/// GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES in its hello) can't mean its replies to the node are backed up: it is
/// taken as item_not_available, a demotion, and the transaction is asked of the other advertiser; it is a strike once
/// that one's copy is accepted
BOOST_AUTO_TEST_CASE( busy_from_peer_not_deferring_replies_counts_as_not_available_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto busy = make_peer( "peer answering busy that doesn't defer its replies" );
    busy->hello().understands_item_busy = true;
    busy->hello().keeps_transactions_by_time = true;
    busy->on( fetch_items_message_type, []( test_peer& self, const message& m )
    {
      const fetch_items_message request = m.as< fetch_items_message >();
      for( const item_hash_t& hash : request.items_to_fetch )
        self.send( item_busy_message( item_id( request.item_type, hash ) ) );
    } );
    connect_active( *busy );
    auto holder = make_peer( "other advertiser" );
    connect_active( *holder );

    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "busy",
                                                            get_default_expiration() );
    const item_hash_t hash = transaction->get_legacy_transaction_message_hash();
    holder->provide( { transaction } );
    busy->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *busy, hash ) != 0; }, reply_timeout ) );
    holder->advertise( { hash } );
    BOOST_REQUIRE( wait_until( [&]() { return holder->was_requested( hash ); }, reply_timeout ) );
    BOOST_CHECK( wait_until( [&]() { return peer_info( *busy )[ "withholding_strikes" ].as_uint64() == 1; }, reply_timeout ) );
    const fc::variant_object info = peer_info( *busy );
    BOOST_CHECK( info[ "transaction_fetching_demoted" ].as_bool() );
    BOOST_CHECK( !info[ "transaction_replies_backlogged" ].as_bool() );
    BOOST_CHECK_EQUAL( times_requested( *busy, hash ), 1u );
    require_kept( *busy );
  } );
}

/// A peer that defers its replies and holds the requests for 4 s before answering busy for all but one transaction
/// of them, which it delivers 100 ms later to be asked again, is busy all the while: once that is more than half of
/// GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC (30 s), after four such rounds, it is demoted for transactions, though not
/// struck
BOOST_AUTO_TEST_CASE( repeated_busy_answers_demoted_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    const fc::microseconds held_for = fc::seconds( 4 );
    // more than it delivers before it is demoted, so that each request it is asked holds one it can deliver
    std::vector< full_transaction_ptr > transactions;
    std::vector< item_hash_t > held;
    for( int i = 0; i < 16; ++i )
    {
      transactions.push_back( build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ),
                                              "held " + std::to_string( i ), get_default_expiration() ) );
      held.push_back( transactions.back()->get_legacy_transaction_message_hash() );
    }

    auto busy = make_peer( "peer holding requests and answering busy" );
    busy->hello().understands_item_busy = true;
    busy->hello().defers_transaction_replies = true;
    busy->provide( transactions );
    // what it holds, answered together held_for after the first of them came; on the peer's thread only
    struct held_requests
    {
      std::vector< item_hash_t > hashes;
      bool answer_scheduled = false;
    };
    auto holding = std::make_shared< held_requests >();
    busy->on( fetch_items_message_type, [holding, held_for]( test_peer& self, const message& m )
    {
      const fetch_items_message request = m.as< fetch_items_message >();
      holding->hashes.insert( holding->hashes.end(), request.items_to_fetch.begin(), request.items_to_fetch.end() );
      if( std::exchange( holding->answer_scheduled, true ) )
        return;
      self.later( held_for, [&self, holding]()
      {
        const std::vector< item_hash_t > hashes = std::exchange( holding->hashes, {} );
        holding->answer_scheduled = false;
        for( size_t i = 1; i < hashes.size(); ++i )
          self.send( item_busy_message( item_id( trx_message_type, hashes[ i ] ) ) );
        // after the busy answers, which the node is to see first
        if( !hashes.empty() )
          self.later( fc::milliseconds( 100 ), [&self, rest = message( fetch_items_message( trx_message_type, { hashes.front() } ) )]()
          {
            self.answer( rest );
          } );
      } );
    } );
    connect_active( *busy );

    busy->advertise( held );
    BOOST_REQUIRE( wait_until( [&]() { return busy->count( fetch_items_message_type ) != 0; }, reply_timeout ) );
    const fc::time_point first_asked = busy->received( fetch_items_message_type ).front().time;
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return peer_info( *busy )[ "transaction_fetching_demoted" ].as_bool(); }, fc::seconds( 40 ) ),
                           "the busy peer was not demoted after " << busy->count( fetch_items_message_type ) << " requests" );
    const fc::microseconds demoted_after = fc::time_point::now() - first_asked;
    BOOST_CHECK_MESSAGE( demoted_after > fc::seconds( GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC / 2 - 1 ),
                         "the busy peer was demoted " << demoted_after.count() / 1000 << " ms after its first request" );
    BOOST_CHECK_GE( busy->count( fetch_items_message_type ), 4u );
    BOOST_CHECK_EQUAL( peer_info( *busy )[ "withholding_strikes" ].as_uint64(), 0u );
    require_kept( *busy );
  } );
}

/// A transaction the chain rejects, delivered under the id the peer advertised, is no delivery: it doesn't clear the
/// strike the peer took for answering item_not_available. A valid one does, once the chain accepted it
BOOST_AUTO_TEST_CASE( rejected_transaction_does_not_clear_strikes_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto peer = make_peer( "peer with a strike" );
    peer->hello().keeps_transactions_by_time = true;
    peer->stop_withholding();
    connect_active( *peer );
    auto holder = make_peer( "peer delivering what the first one withheld" );
    connect_active( *holder );
    const full_transaction_ptr missed = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "missed",
                                                       get_default_expiration() );
    peer->advertise( { missed->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( missed->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    holder->provide( { missed } );
    holder->advertise( { missed->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer_info( *peer )[ "withholding_strikes" ].as_uint64() == 1; }, reply_timeout ) );
    // demoted for transactions meanwhile
    fc::usleep( fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) );

    // from an account that doesn't exist
    const full_transaction_ptr fabricated = build_transfer( "nobody", HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "fabricated",
                                                           get_default_expiration() );
    peer->provide( { fabricated } );
    peer->advertise( { fabricated->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( fabricated->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_CHECK_EQUAL( peer_info( *peer )[ "withholding_strikes" ].as_uint64(), 1u );

    const full_transaction_ptr valid = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "valid",
                                                      get_default_expiration() );
    peer->provide( { valid } );
    peer->advertise( { valid->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( valid->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    BOOST_CHECK( wait_until( [&]() { return peer_info( *peer )[ "withholding_strikes" ].as_uint64() == 0; }, reply_timeout ) );
    require_kept( *peer );
  } );
}

/// A fast-confirm the chain ignores (from a witness off the schedule), delivered under the id the peer advertised, is
/// no delivery: it doesn't clear the strike the peer took for answering item_not_available, and the peer is kept. One
/// the chain records does
BOOST_AUTO_TEST_CASE( ignored_fast_confirm_does_not_clear_strikes_test )
{
  start_node( "", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto peer = make_peer( "peer with a strike" );
    peer->hello().keeps_transactions_by_time = true;
    peer->stop_withholding();
    connect_active( *peer );
    auto holder = make_peer( "peer delivering what the first one withheld" );
    connect_active( *holder );
    const full_transaction_ptr missed = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "missed",
                                                       get_default_expiration() );
    peer->advertise( { missed->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( missed->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    holder->provide( { missed } );
    holder->advertise( { missed->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer_info( *peer )[ "withholding_strikes" ].as_uint64() == 1; }, reply_timeout ) );
    // demoted for transactions meanwhile
    fc::usleep( fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC + 1 ) );

    witness_block_approve_operation unscheduled;
    unscheduled.witness = "nobody";
    unscheduled.block_id = head_block_id();
    const full_transaction_ptr ignored = build_transaction( unscheduled, get_default_expiration() );
    peer->provide( { ignored } );
    peer->advertise( { ignored->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( ignored->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_CHECK_EQUAL( peer_info( *peer )[ "withholding_strikes" ].as_uint64(), 1u );

    witness_block_approve_operation ahead;
    ahead.witness = HIVE_INIT_MINER_NAME;
    ahead.block_id = fake_block_id( get_block_num() + 2, "recorded approval" );
    const full_transaction_ptr recorded = build_transaction( ahead, get_default_expiration() );
    peer->provide( { recorded } );
    peer->advertise( { recorded->get_legacy_transaction_message_hash() } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( recorded->get_legacy_transaction_message_hash() ); }, reply_timeout ) );
    BOOST_CHECK( wait_until( [&]() { return peer_info( *peer )[ "withholding_strikes" ].as_uint64() == 0; }, reply_timeout ) );
    require_kept( *peer );
  } );
}

/// A block the node only stores on a shorter fork, delivered by a peer that has a strike, is no delivery to the node:
/// it doesn't clear the strike. The strike is for a block the peer advertised and answered item_not_available for,
/// which another peer then delivered
BOOST_AUTO_TEST_CASE( fork_only_block_does_not_clear_strikes_test )
{
  const std::vector< block_ptr > fork = generate_chain( 7, 6 );
  const std::vector< block_ptr > chain = generate_chain( 7 );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );
    // it has the fork up to its block 6, and neither the fork's block 7 nor the chain's
    auto peer = connect_live_peer( "peer on a shorter fork", std::vector< block_ptr >( fork.begin(), fork.begin() + 6 ) );
    peer->stop_withholding();
    const item_hash_t missing( chain[ 6 ]->get_block_id() );
    peer->advertise( block_message_type, { missing } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( missing ); }, reply_timeout ) );
    auto holder = connect_live_peer( "peer delivering the chain", chain );
    holder->advertise( block_message_type, { missing } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_REQUIRE( wait_until( [&]() { return peer_info( *peer )[ "withholding_strikes" ].as_uint64() == 1; }, reply_timeout ) );

    const item_hash_t fork_block( fork[ 5 ]->get_block_id() );
    peer->advertise( block_message_type, { fork_block } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( fork_block ); }, reply_timeout ) );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_REQUIRE( head_block_id() == chain[ 6 ]->get_block_id() );
    BOOST_CHECK_EQUAL( peer_info( *peer )[ "withholding_strikes" ].as_uint64(), 1u );
    require_kept( *peer );
  } );
}

/// A block on the head whose producer signature doesn't match its witness's key is refused without blaming its
/// sender: the connection stays, the block is neither advertised to an in-sync peer nor fetched again when another
/// peer advertises it, and the genuine block of that height applies. Recent blocks, so the node would advertise them.
BOOST_AUTO_TEST_CASE( block_with_mismatched_signature_refused_quietly_test )
{
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 45 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const std::vector< block_ptr > chain = generate_chain( 7 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );
    auto observer = make_peer( "in-sync peer" );
    connect_in_sync( *observer );

    const block_ptr mismatched = with_bad_signature( chain[ 6 ] );
    const item_hash_t mismatched_id( mismatched->get_block_id() );
    auto sender = connect_live_peer( "peer relaying the block", { mismatched } );
    sender->advertise( block_message_type, { mismatched_id } );
    BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( mismatched_id ); }, reply_timeout ) );
    auto second = connect_live_peer( "second peer relaying the block", { mismatched } );
    second->advertise( block_message_type, { mismatched_id } );
    require_kept( *sender );
    BOOST_CHECK_EQUAL( times_requested( *second, mismatched_id ), 0u );
    BOOST_CHECK( !block_advertised( *observer, mismatched_id ) );
    BOOST_CHECK( !get_block_reader().is_known_block( mismatched->get_block_id() ) );
    BOOST_CHECK_EQUAL( get_block_num(), 6u );

    auto holder = connect_live_peer( "peer delivering the chain", chain );
    holder->advertise( block_message_type, { item_hash_t( chain[ 6 ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );
    require_kept( *sender );
  } );
}

/// A live block on another branch naming a producer that is no witness is refused for its producer without
/// blaming its sender (honest peers relay such blocks unchecked): it is neither stored nor advertised to an in-sync
/// peer, nor fetched again when another peer advertises it, while a block of that branch whose producer fits is
/// advertised, as before. A block whose parent the node doesn't have is kept unchecked: not advertised, and a peer
/// asking for it gets it. Recent blocks, so the node would advertise them.
BOOST_AUTO_TEST_CASE( fork_block_refused_for_its_producer_and_unlinked_block_served_but_not_advertised_test )
{
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 45 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const std::vector< block_ptr > fork = generate_chain( 7, 6 );
  const std::vector< block_ptr > chain = generate_chain( 6 );
  BOOST_REQUIRE( fork[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );
    auto observer = make_peer( "in-sync peer" );
    connect_in_sync( *observer );

    const block_ptr checked = fork[ 5 ];
    const block_ptr refused = block_by_on( fork[ 5 ], fork[ 5 ]->get_block_header().previous, "nobody", init_account_priv_key );
    const block_ptr unchecked = block_on( fork[ 6 ], fake_block_id( 6, "parent the node doesn't have" ), init_account_priv_key );
    auto sender = connect_live_peer( "peer relaying another branch", { checked, refused } );
    sender->advertise( block_message_type, { item_hash_t( checked->get_block_id() ), item_hash_t( refused->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( refused->get_block_id() ); }, reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]() { return block_advertised( *observer, checked->get_block_id() ); }, reply_timeout ) );
    require_kept( *sender );
    BOOST_CHECK( !block_advertised( *observer, refused->get_block_id() ) );
    BOOST_CHECK( !get_block_reader().is_known_block( refused->get_block_id() ) );
    auto second = connect_live_peer( "second peer relaying the refused block", { refused } );
    second->advertise( block_message_type, { item_hash_t( refused->get_block_id() ) } );
    require_kept( *second );
    BOOST_CHECK_EQUAL( times_requested( *second, refused->get_block_id() ), 0u );
    BOOST_CHECK( head_block_id() == chain[ 5 ]->get_block_id() );

    auto unlinked_sender = connect_live_peer( "peer relaying a block whose parent the node doesn't have", { unchecked } );
    unlinked_sender->advertise( block_message_type, { item_hash_t( unchecked->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return get_chain_plugin().is_unchecked_block( unchecked->get_block_id() ); }, reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_CHECK( !block_advertised( *observer, unchecked->get_block_id() ) );

    observer->send( fetch_items_message( block_message_type, { unchecked->get_block_id() } ) );
    BOOST_REQUIRE( observer->wait_for( compressed_block_message_type, reply_timeout ) );
    const compressed_block_message served =
      observer->received( compressed_block_message_type ).back().msg.as_compressed_block_message();
    BOOST_CHECK( served.full_block->get_block_id() == unchecked->get_block_id() );
    require_kept( *observer );
  } );
}

/// A peer relays live GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER blocks of another branch at the node's head height,
/// on the head's parent, by the witness of the head, signed with keys that witness doesn't have: each is kept unchecked
/// (the newest of them stored, MAX_UNCHECKED_BLOCKS_PER_HEIGHT at one height). Within
/// GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC, one more such block of that peer is ignored, not stored, without a
/// strike, while its block on the node's head is applied and another peer's such block is kept unchecked. Recent
/// blocks, so the node takes them as live blocks.
BOOST_AUTO_TEST_CASE( live_blocks_kept_unchecked_past_peer_rate_ignored_test )
{
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 45 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const auto unchecked = [&]( uint32_t i )
  {
    return block_on( chain[ 5 ], chain[ 4 ]->get_block_id(),
                     fc::ecc::private_key::regenerate( fc::sha256::hash( "key no witness has " + std::to_string( i ) ) ) );
  };
  std::vector< block_ptr > kept;
  for( uint32_t i = 0; i < GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER; ++i )
    kept.push_back( unchecked( i ) );
  const block_ptr ignored = unchecked( GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER );
  const block_ptr of_another_peer = unchecked( GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER + 1 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );
    std::vector< block_ptr > relayed = kept;
    relayed.push_back( ignored );
    relayed.push_back( chain[ 6 ] );
    auto sender = connect_live_peer( "peer relaying blocks the node keeps unchecked", relayed );
    for( const block_ptr& block : kept )
    {
      sender->advertise( block_message_type, { item_hash_t( block->get_block_id() ) } );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_chain_plugin().is_unchecked_block( block->get_block_id() ); }, reply_timeout ),
                             "the node did not keep block " << block->get_block_id().str() << " unchecked" );
    }

    sender->advertise( block_message_type, { item_hash_t( ignored->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( ignored->get_block_id() ); }, reply_timeout ) );
    require_kept( *sender );
    BOOST_CHECK( !get_block_reader().is_known_block( ignored->get_block_id() ) );

    sender->advertise( block_message_type, { item_hash_t( chain[ 6 ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );

    auto other = connect_live_peer( "another peer relaying a block the node keeps unchecked", { of_another_peer } );
    other->advertise( block_message_type, { item_hash_t( of_another_peer->get_block_id() ) } );
    BOOST_CHECK( wait_until( [&]() { return get_chain_plugin().is_unchecked_block( of_another_peer->get_block_id() ); }, reply_timeout ) );
    require_kept( *sender );
    require_kept( *other );
  } );
}

/// A peer serves for sync a branch from block 10 up to the node's head height, signed with a key its witness doesn't
/// have: the node keeps its blocks unchecked. The peer then relays live blocks at the head height, on the head's parent,
/// signed with keys that witness doesn't have, up to GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER kept unchecked with the
/// sync ones: one more is ignored, not stored. Within GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC, the peer serves another
/// such branch and tells the node its head: the node fetches the branch's blocks for sync but stores none. The peer is
/// kept throughout, and the node stays on its chain. Recent blocks, so the node takes the relayed ones as live blocks.
BOOST_AUTO_TEST_CASE( sync_blocks_kept_unchecked_count_toward_peer_rate_test )
{
  // below block HIVE_START_MINER_VOTING_BLOCK, the last irreversible block is HIVE_MAX_WITNESSES below the head
  const uint32_t head_num = 29;
  BOOST_REQUIRE_LT( head_num, uint32_t( HIVE_START_MINER_VOTING_BLOCK ) );
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - head_num * HIVE_BLOCK_INTERVAL - 24 ) /
                                        HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const std::vector< block_ptr > chain = generate_chain( head_num );
  const std::vector< block_ptr > fork = generate_chain( head_num, 11 );
  BOOST_REQUIRE( fork[ 9 ]->get_block_id() == chain[ 9 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 10 ]->get_block_id() != chain[ 10 ]->get_block_id() );
  const auto key_no_witness_has = []( const std::string& seed )
  {
    return fc::ecc::private_key::regenerate( fc::sha256::hash( "key no witness has " + seed ) );
  };
  // the chain up to block 10, then the fork's blocks signed with the key of @p seed
  const auto branch_of = [&]( const std::string& seed )
  {
    std::vector< block_ptr > branch( chain.begin(), chain.begin() + 10 );
    for( size_t i = 10; i < fork.size(); ++i )
      branch.push_back( block_on( fork[ i ], branch.back()->get_block_id(), key_no_witness_has( seed ) ) );
    return branch;
  };
  const std::vector< block_ptr > synced = branch_of( "synced" );
  const std::vector< block_ptr > synced_later = branch_of( "synced later" );
  const uint32_t synced_unchecked = head_num - 10;
  BOOST_REQUIRE_LT( synced_unchecked, uint32_t( GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER ) );
  std::vector< block_ptr > relayed;
  for( uint32_t i = synced_unchecked; i <= GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER; ++i )
    relayed.push_back( block_on( chain[ head_num - 1 ], chain[ head_num - 2 ]->get_block_id(), key_no_witness_has( std::to_string( i ) ) ) );
  const block_ptr ignored = relayed.back();
  relayed.pop_back();
  start_node();
  run( [&]()
  {
    sync_node( chain, head_num );
    auto peer = make_peer( "peer delivering blocks the node keeps unchecked" );
    peer->serve_blocks( synced );
    peer->provide_blocks( relayed );
    peer->provide_blocks( { ignored } );
    peer->connect( node_endpoint() );
    for( size_t i = 10; i < synced.size(); ++i )
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_chain_plugin().is_unchecked_block( synced[ i ]->get_block_id() ); }, reply_timeout ),
                             "the node did not keep sync block #" << i + 1 << " unchecked" );
    BOOST_REQUIRE( wait_until( [&]() { return peer->in_sync(); }, reply_timeout ) );

    for( const block_ptr& block : relayed )
    {
      peer->advertise( block_message_type, { item_hash_t( block->get_block_id() ) } );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_chain_plugin().is_unchecked_block( block->get_block_id() ); }, reply_timeout ),
                             "the node did not keep block " << block->get_block_id().str() << " unchecked" );
    }
    peer->advertise( block_message_type, { item_hash_t( ignored->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( ignored->get_block_id() ); }, reply_timeout ) );
    fc::usleep( quiet_period );
    BOOST_CHECK( !get_block_reader().is_known_block( ignored->get_block_id() ) );

    peer->serve_blocks( synced_later );
    peer->tell_head( synced_later.back()->get_block_id() );
    BOOST_REQUIRE( wait_until( [&]() { return peer->was_requested( synced_later[ 10 ]->get_block_id() ); }, reply_timeout ) );
    fc::usleep( quiet_period );
    for( size_t i = 10; i < synced_later.size(); ++i )
      BOOST_CHECK_MESSAGE( !get_block_reader().is_known_block( synced_later[ i ]->get_block_id() ), "block #" << i + 1 << " was stored" );
    require_kept( *peer );
    BOOST_CHECK( head_block_id() == chain[ head_num - 1 ]->get_block_id() );
  } );
}

/// Two nodes: a peer that reaches only the node under test (a hived node connected to it alone) ends on another branch
/// once that branch wins. The node stores a block of that branch whose producer changed its signing key on that branch
/// as checked, and advertises it as any block of another branch. Recent blocks, so the node advertises them.
BOOST_AUTO_TEST_CASE( isolated_peer_follows_switch_to_block_signed_with_key_set_on_branch_test )
{
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 45 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const fc::ecc::private_key new_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "new signing key" ) ) );
  const std::vector< block_ptr > branch = generate_chain_changing_key( 8, 6, new_key );
  const std::vector< block_ptr > chain = generate_chain( 7 );
  BOOST_REQUIRE( branch[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( branch[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  BOOST_REQUIRE( branch[ 6 ]->get_signing_key() == public_key_type( new_key.get_public_key() ) );
  start_node( R"("peer_advertising_disabled":true)" );
  fc::temp_directory isolated_dir( hive::utilities::temp_directory_path() );
  second_node isolated( isolated_dir.path(), get_genesis_time(), get_logging_config() );
  BOOST_SCOPE_EXIT( &isolated ) { isolated.stop(); } BOOST_SCOPE_EXIT_END
  run( [&]()
  {
    sync_node( chain, 7 );
    isolated.p2p().add_node( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return isolated.head_block_id() == chain[ 6 ]->get_block_id(); }, fc::seconds( 30 ) ),
                           "the isolated node did not sync from the node, its head is #" << isolated.get_block_num() );

    const block_ptr& parent = branch[ 5 ];
    const block_ptr& with_new_key = branch[ 6 ];
    const block_ptr& tip = branch[ 7 ];
    auto sender = connect_live_peer( "peer relaying the other branch", branch );
    sender->advertise( block_message_type, { item_hash_t( parent->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( parent->get_block_id() ); }, reply_timeout ) );
    sender->advertise( block_message_type, { item_hash_t( with_new_key->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( with_new_key->get_block_id() ); }, reply_timeout ) );
    BOOST_CHECK( !get_chain_plugin().is_unchecked_block( with_new_key->get_block_id() ) );
    BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );

    sender->advertise( block_message_type, { item_hash_t( tip->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return head_block_id() == tip->get_block_id(); }, reply_timeout ),
                           "the node did not switch to the other branch, its head is #" << get_block_num() );
    BOOST_CHECK_MESSAGE( wait_until( [&]() { return isolated.head_block_id() == tip->get_block_id(); }, fc::seconds( 30 ) ),
                         "the isolated node did not follow the switch, its head is #" << isolated.get_block_num() );
    require_kept( *sender );
  } );
}

/// A block of another branch whose producer set a new signing key on that branch, signed with that key, is advertised
/// to an in-sync peer as soon as it is stored, before a switch applies it, as any block of another branch whose
/// producer fits; a copy signed with another key is advertised to no peer, and its sender is kept. A block on the head
/// built on a block whose slot is not after its parent's is refused as well. The node switches when the branch gets
/// longer. Recent blocks, so the node advertises them.
BOOST_AUTO_TEST_CASE( fork_block_advertised_when_stored_if_its_producer_fits_test )
{
  set_genesis_time( fc::time_point_sec( ( fc::time_point::now().sec_since_epoch() - 45 ) / HIVE_BLOCK_INTERVAL * HIVE_BLOCK_INTERVAL ) );
  const fc::ecc::private_key new_key = fc::ecc::private_key::regenerate( fc::sha256::hash( std::string( "new signing key" ) ) );
  const std::vector< block_ptr > branch = generate_chain_changing_key( 8, 6, new_key );
  const std::vector< block_ptr > chain = generate_chain( 7 );
  BOOST_REQUIRE( branch[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( branch[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  // a block in the slot of its parent, and a block built on it
  const block_ptr same_slot = with_timestamp( chain[ 5 ], chain[ 4 ]->get_block_header().timestamp, init_account_priv_key );
  const block_ptr on_same_slot = block_on( chain[ 6 ], same_slot->get_block_id(), init_account_priv_key );
  start_node();
  run( [&]()
  {
    sync_node( chain, 7 );
    auto observer = make_peer( "in-sync peer" );
    connect_in_sync( *observer );

    // each block once the one before it is stored, so none comes before its parent
    const auto deliver = [&]( test_peer& sender, const block_ptr& block )
    {
      sender.advertise( block_message_type, { item_hash_t( block->get_block_id() ) } );
      BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( block->get_block_id() ); }, reply_timeout ) );
    };

    {
      auto sender = connect_live_peer( "peer relaying a block in its parent's slot", { same_slot, on_same_slot } );
      sender->advertise( block_message_type, { item_hash_t( same_slot->get_block_id() ) } );
      BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( same_slot->get_block_id() ); }, reply_timeout ) );
      sender->advertise( block_message_type, { item_hash_t( on_same_slot->get_block_id() ) } );
      require_kept( *sender );
      BOOST_CHECK( !get_block_reader().is_known_block( same_slot->get_block_id() ) );
      BOOST_CHECK( !get_block_reader().is_known_block( on_same_slot->get_block_id() ) );
      BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );
      BOOST_CHECK( !block_advertised( *observer, same_slot->get_block_id() ) );
    }

    const block_ptr& with_new_key = branch[ 6 ];
    const block_ptr with_other_key = with_bad_signature( with_new_key );
    const block_ptr& tip = branch[ 7 ];
    auto sender = connect_live_peer( "peer relaying a branch that wins", { branch[ 5 ], with_new_key, with_other_key, tip } );
    deliver( *sender, branch[ 5 ] );
    sender->advertise( block_message_type, { item_hash_t( with_other_key->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( with_other_key->get_block_id() ); }, reply_timeout ) );
    deliver( *sender, with_new_key );
    BOOST_CHECK( !get_chain_plugin().is_unchecked_block( with_new_key->get_block_id() ) );
    BOOST_CHECK( wait_until( [&]() { return block_advertised( *observer, with_new_key->get_block_id() ); }, reply_timeout ) );
    BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );
    sender->advertise( block_message_type, { item_hash_t( tip->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return head_block_id() == tip->get_block_id(); }, reply_timeout ),
                           "the node did not switch to the other branch, its head is #" << get_block_num() );
    BOOST_CHECK( wait_until( [&]() { return block_advertised( *observer, tip->get_block_id() ); }, reply_timeout ) );
    BOOST_CHECK( !block_advertised( *observer, with_other_key->get_block_id() ) );
    require_kept( *sender );
  } );
}

/// A switch that fails at a block of the new branch below the block that completed the branch is refused without
/// blaming the peer that sent the completing block: the connection stays, without a strike, the head stays and the
/// branch is removed. A switch that fails at the completing block itself is handled as before: the blocks below it
/// stay applied and the peer that sent it is disconnected. Both failing blocks fit their branch as blocks of their
/// producer, and fail when applied.
BOOST_AUTO_TEST_CASE( switch_failing_at_lower_block_refused_quietly_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const std::vector< block_ptr > fork = generate_chain( 8, 6 );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  // a copy of @p block on @p previous carrying a state stamp no state stamp is due for, so it fails when applied
  const auto failing_on = [&]( const block_ptr& block, const block_id_type& previous )
  {
    hive::protocol::block_header header = block->get_block_header();
    header.previous = previous;
    header.extensions.insert( hive::protocol::state_stamp() );
    return hive::chain::full_block_type::create_from_block_header_and_transactions( header, block->get_full_transactions(),
                                                                                   &init_account_priv_key );
  };
  const block_ptr failing = failing_on( fork[ 5 ], fork[ 4 ]->get_block_id() );
  const block_ptr above = block_on( fork[ 6 ], failing->get_block_id(), init_account_priv_key );
  const block_ptr tip = block_on( fork[ 7 ], above->get_block_id(), init_account_priv_key );
  const block_ptr failing_tip = failing_on( fork[ 7 ], fork[ 6 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, 7 );
    // each block once the one before it is stored, so none comes before its parent
    const auto deliver = [&]( test_peer& sender, const block_ptr& block )
    {
      sender.advertise( block_message_type, { item_hash_t( block->get_block_id() ) } );
      BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( block->get_block_id() ); }, reply_timeout ) );
    };

    auto sender = connect_live_peer( "peer relaying a branch that fails below its last block", { failing, above, tip } );
    deliver( *sender, failing );
    deliver( *sender, above );
    sender->advertise( block_message_type, { item_hash_t( tip->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return sender->was_requested( tip->get_block_id() ); }, reply_timeout ) );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return !get_block_reader().is_known_block( failing->get_block_id() ); }, reply_timeout ),
                           "the node did not try the switch" );
    require_kept( *sender );
    BOOST_CHECK_EQUAL( peer_info( *sender )[ "withholding_strikes" ].as_uint64(), 0u );
    BOOST_CHECK( head_block_id() == chain[ 6 ]->get_block_id() );
    BOOST_CHECK( !get_block_reader().is_known_block( above->get_block_id() ) );
    BOOST_CHECK( !get_block_reader().is_known_block( tip->get_block_id() ) );

    auto second = connect_live_peer( "peer relaying a branch whose last block fails", { fork[ 5 ], fork[ 6 ], failing_tip } );
    deliver( *second, fork[ 5 ] );
    deliver( *second, fork[ 6 ] );
    second->advertise( block_message_type, { item_hash_t( failing_tip->get_block_id() ) } );
    require_closed_with( *second, "deemed to be invalid" );
    BOOST_CHECK( head_block_id() == fork[ 6 ]->get_block_id() );
    BOOST_CHECK( !sender->closed() );
  } );
}

/// A live block whose transaction fails when applied, completing a branch the node switches to, makes the node
/// disconnect its sender with a closing_connection_message a released peer decodes, carrying the error: the error
/// capturing the transaction is cut to what fits the serializer's recursion limit.
BOOST_AUTO_TEST_CASE( block_with_failing_transaction_closed_with_decodable_reason_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  const std::vector< block_ptr > fork = generate_chain( 8, 6 );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, 7 );
    // the last block of the fork with a transfer of more than the init miner has, so it fails when applied
    signed_transaction overdraft;
    transfer_operation transfer;
    transfer.from = HIVE_INIT_MINER_NAME;
    transfer.to = HIVE_NULL_ACCOUNT;
    transfer.amount = asset( std::numeric_limits< int64_t >::max() / 2, HIVE_SYMBOL );
    transfer.memo = "more than the sender has";
    overdraft.operations.emplace_back( transfer );
    overdraft.set_reference_block( fork[ 6 ]->get_block_id() );
    overdraft.set_expiration( fork[ 7 ]->get_block_header().timestamp + HIVE_MAX_TIME_UNTIL_EXPIRATION / 2 );
    std::vector< full_transaction_ptr > transactions = fork[ 7 ]->get_full_transactions();
    transactions.push_back( build_transaction( overdraft ) );
    const block_ptr failing_tip = hive::chain::full_block_type::create_from_block_header_and_transactions(
      fork[ 7 ]->get_block_header(), transactions, &init_account_priv_key );
    auto sender = connect_live_peer( "peer relaying a branch whose last block has a failing transaction",
                                     { fork[ 5 ], fork[ 6 ], failing_tip } );
    for( const block_ptr& block : { fork[ 5 ], fork[ 6 ] } )
    {
      sender->advertise( block_message_type, { item_hash_t( block->get_block_id() ) } );
      BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( block->get_block_id() ); }, reply_timeout ) );
    }
    sender->advertise( block_message_type, { item_hash_t( failing_tip->get_block_id() ) } );
    require_closed_with( *sender, "deemed to be invalid" );
    const fc::optional< closing_connection_message > closing = sender->closing_message();
    BOOST_CHECK( closing->closing_due_to_error );
    BOOST_REQUIRE_MESSAGE( closing->error, "the closing message carries no error" );
    const std::string error_text = closing->error->to_string();
    BOOST_CHECK_MESSAGE( error_text.find( "more than the sender has" ) != std::string::npos,
                         "the error '" << error_text << "' does not name the failing transfer" );
    BOOST_CHECK( head_block_id() == fork[ 6 ]->get_block_id() );
    BOOST_CHECK( !get_block_reader().is_known_block( failing_tip->get_block_id() ) );
  } );
}

/// A peer that delivers for sync a block that can't be valid on its branch (the first block of a branch longer than the
/// node's chain, naming a producer that is no witness) listed that block as part of its chain: it is disconnected and
/// banned, so dialing the node again with its node key it is rejected. A peer that relays another such block live is
/// kept, without a strike, and that block is not fetched again from another peer. The node stays on its chain.
BOOST_AUTO_TEST_CASE( sync_peer_of_block_refused_for_its_producer_banned_test )
{
  const std::vector< block_ptr > chain = generate_chain( 6 );
  const std::vector< block_ptr > fork = generate_chain( 9, 5 );
  BOOST_REQUIRE( fork[ 3 ]->get_block_id() == chain[ 3 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() != chain[ 4 ]->get_block_id() );
  // the fork from its block 5 on, the first block of it naming @p producer and signed with @p key, so the rest builds on it
  const auto branch_of = [&]( const std::string& producer, const fc::ecc::private_key& key )
  {
    std::vector< block_ptr > branch( fork.begin(), fork.begin() + 4 );
    branch.push_back( block_by_on( fork[ 4 ], fork[ 3 ]->get_block_id(), producer, key ) );
    for( size_t i = 5; i < fork.size(); ++i )
      branch.push_back( block_on( fork[ i ], branch.back()->get_block_id(), init_account_priv_key ) );
    return branch;
  };
  const std::vector< block_ptr > synced_branch = branch_of( "nobody", init_account_priv_key );
  const block_ptr relayed = branch_of( "noone", init_account_priv_key )[ 4 ];
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );

    auto relay = connect_live_peer( "peer relaying a block refused for its producer", { relayed } );
    relay->advertise( block_message_type, { item_hash_t( relayed->get_block_id() ) } );
    BOOST_REQUIRE( wait_until( [&]() { return relay->was_requested( relayed->get_block_id() ); }, reply_timeout ) );
    auto second_relay = connect_live_peer( "second peer relaying it", { relayed } );
    second_relay->advertise( block_message_type, { item_hash_t( relayed->get_block_id() ) } );
    require_kept( *relay );
    require_kept( *second_relay );
    BOOST_CHECK_EQUAL( peer_info( *relay )[ "withholding_strikes" ].as_uint64(), 0u );
    BOOST_CHECK_EQUAL( times_requested( *second_relay, relayed->get_block_id() ), 0u );
    BOOST_CHECK( !get_block_reader().is_known_block( relayed->get_block_id() ) );

    auto source = make_peer( "peer serving a branch refused for its producer" );
    source->serve_blocks( synced_branch );
    source->connect( node_endpoint() );
    require_closed_with( *source, "producer does not fit" );
    BOOST_CHECK( !get_block_reader().is_known_block( synced_branch[ 4 ]->get_block_id() ) );
    BOOST_CHECK( head_block_id() == chain[ 5 ]->get_block_id() );

    auto again = make_peer( "the banned peer again" );
    again->hello().key = source->key();
    again->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( again->wait_closed( reply_timeout ), "the node did not close the connection" );
    const fc::optional< connection_rejected_message > rejection = again->rejection();
    BOOST_REQUIRE_MESSAGE( rejection, "the node did not reject the hello" );
    BOOST_CHECK_MESSAGE( rejection->reason_string.find( "won't take you back" ) != std::string::npos,
                         "rejection reason '" << rejection->reason_string << "'" );
    BOOST_CHECK( !relay->closed() );
    BOOST_CHECK( head_block_id() == chain[ 5 ]->get_block_id() );
  } );
}

/// A peer delivers for sync a branch whose first block can't be valid on it (it names a producer that is no witness),
/// before a peer delivering a longer branch from the same fork point whose blocks are valid: the first peer is
/// disconnected and banned, the second is kept, and the node switches to its branch.
BOOST_AUTO_TEST_CASE( junk_branch_before_valid_branch_bans_only_its_peer_test )
{
  const std::vector< block_ptr > chain = generate_chain( 6 );
  const std::vector< block_ptr > fork = generate_chain( 9, 5 );
  BOOST_REQUIRE( fork[ 3 ]->get_block_id() == chain[ 3 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() != chain[ 4 ]->get_block_id() );
  std::vector< block_ptr > junk( fork.begin(), fork.begin() + 4 );
  junk.push_back( block_by_on( fork[ 4 ], fork[ 3 ]->get_block_id(), "nobody", init_account_priv_key ) );
  for( size_t i = 5; i < fork.size(); ++i )
    junk.push_back( block_on( fork[ i ], junk.back()->get_block_id(), init_account_priv_key ) );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );

    auto junk_source = make_peer( "peer serving a junk branch" );
    junk_source->serve_blocks( junk );
    junk_source->connect( node_endpoint() );
    require_closed_with( *junk_source, "producer does not fit" );
    BOOST_CHECK( head_block_id() == chain[ 5 ]->get_block_id() );

    auto source = make_peer( "peer serving a valid branch" );
    source->serve_blocks( fork );
    source->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return head_block_id() == fork.back()->get_block_id(); }, fc::seconds( 30 ) ),
                           "the node did not switch to the valid branch, its head is #" << get_block_num() );
    require_kept( *source );
    for( size_t i = 4; i < junk.size(); ++i )
      BOOST_CHECK( !get_block_reader().is_known_block( junk[ i ]->get_block_id() ) );
  } );
}

/// A node bans a peer that delivered for sync a block that can't be valid on its branch, and rejects it when it dials
/// again. Restarted in the same data directory, the node takes that peer up: no ban outlives the node. The node is a
/// restartable_node, the case's own node not started, so that nothing the nodes do as they stop reaches it.
BOOST_AUTO_TEST_CASE( ban_of_sync_peer_gone_after_restart_test )
{
  const std::vector< block_ptr > chain = generate_chain( 6 );
  const std::vector< block_ptr > fork = generate_chain( 9, 5 );
  BOOST_REQUIRE( fork[ 3 ]->get_block_id() == chain[ 3 ]->get_block_id() );
  std::vector< block_ptr > junk( fork.begin(), fork.begin() + 4 );
  junk.push_back( block_by_on( fork[ 4 ], fork[ 3 ]->get_block_id(), "nobody", init_account_priv_key ) );
  for( size_t i = 5; i < fork.size(); ++i )
    junk.push_back( block_on( fork[ i ], junk.back()->get_block_id(), init_account_priv_key ) );
  fc::temp_directory node_dir( hive::utilities::temp_directory_path() );
  const auto peer_of = [&]( restartable_node& node, const std::string& name )
  {
    return std::make_unique< test_peer >( peer_thread, node.db->get_chain_id(), name );
  };
  // as run() does: the nodes' own threads go on while this one waits
  fc::thread body_thread;
  body_thread.async( [&]()
  {
    fc::ecc::private_key banned_key;
    {
      restartable_node node( node_dir.path(), get_genesis_time(), get_logging_config() );
      BOOST_SCOPE_EXIT( &node ) { node.stop(); } BOOST_SCOPE_EXIT_END
      auto source = peer_of( node, "initial source" );
      source->serve_blocks( chain );
      source->connect( node.endpoint() );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return node.head_block_id() == chain.back()->get_block_id(); }, fc::seconds( 30 ) ),
                             "the node did not sync" );

      auto junk_source = peer_of( node, "peer serving a junk branch" );
      junk_source->serve_blocks( junk );
      junk_source->connect( node.endpoint() );
      require_closed_with( *junk_source, "producer does not fit" );
      banned_key = junk_source->key();

      auto again = peer_of( node, "the banned peer again" );
      again->hello().key = banned_key;
      again->connect( node.endpoint() );
      BOOST_REQUIRE_MESSAGE( again->wait_closed( reply_timeout ), "the node did not close the connection" );
      BOOST_REQUIRE_MESSAGE( again->rejection(), "the node did not reject the hello" );
    }

    restartable_node restarted( node_dir.path(), get_genesis_time(), get_logging_config() );
    BOOST_SCOPE_EXIT( &restarted ) { restarted.stop(); } BOOST_SCOPE_EXIT_END
    auto after_restart = peer_of( restarted, "the banned peer after the restart" );
    after_restart->hello().key = banned_key;
    after_restart->connect( restarted.endpoint() );
    BOOST_CHECK_MESSAGE( after_restart->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                         "the restarted node did not take up the peer" );
    BOOST_CHECK( !after_restart->rejection() );
  } ).wait();
}

/// Connection limit (category 2): with maximum_number_of_connections connections, the next peer's hello is
/// rejected with not_accepting_connections
BOOST_AUTO_TEST_CASE( connection_limit_test )
{
  start_node( R"("maximum_number_of_connections":2,"desired_number_of_connections":1)" );
  run( [&]()
  {
    auto first = make_peer( "first" );
    connect_active( *first );
    auto second = make_peer( "second" );
    connect_active( *second );
    auto third = make_peer( "third" );
    third->connect( node_endpoint() );
    require_rejected( *third, rejection_reason_code::not_accepting_connections );
    require_kept( *first );
    require_kept( *second );
  } );
}

/// The per-host connection limit leaves loopback alone by default, where local test networks run all their nodes:
/// with a limit of 1, three peers from 127.0.0.1 are all accepted
BOOST_AUTO_TEST_CASE( loopback_not_limited_per_host_test )
{
  start_node( R"("maximum_connections_per_host":1)" );
  run( [&]()
  {
    auto first = make_peer( "first" );
    connect_active( *first );
    auto second = make_peer( "second" );
    connect_active( *second );
    auto third = make_peer( "third" );
    connect_active( *third );
    require_kept( *first );
    require_kept( *second );
  } );
}

/// With loopback not exempt, it is one host like any other: with a limit of 1, a second peer's hello is rejected
/// with too_many_connections_from_host while the first is connected, and the first is kept. Once the first is
/// gone, the next peer is accepted
BOOST_AUTO_TEST_CASE( hello_over_per_host_limit_rejected_test )
{
  start_node( R"("maximum_connections_per_host":1,"host_limit_exempt_subnets":[])" );
  run( [&]()
  {
    auto first = make_peer( "first" );
    connect_active( *first );
    auto second = make_peer( "second on the host" );
    second->connect( node_endpoint() );
    require_rejected( *second, rejection_reason_code::too_many_connections_from_host );
    BOOST_CHECK( second->rejection()->reason_string.find( "nodes on your host" ) != std::string::npos );
    require_kept( *first );

    first->close();
    BOOST_REQUIRE( wait_until( [&]() { return !node_lists( *first ); }, reply_timeout ) );
    auto third = make_peer( "third, after the first left" );
    connect_active( *third );
  } );
}

/// An exempt address stands in for a proxy that rewrites the source address of every inbound peer: with a limit
/// of 1 and 127.0.0.1 exempt, three peers from it are all accepted
BOOST_AUTO_TEST_CASE( exempt_address_not_limited_per_host_test )
{
  start_node( R"("maximum_connections_per_host":1,"host_limit_exempt_subnets":["127.0.0.1"])" );
  run( [&]()
  {
    auto first = make_peer( "first via the proxy" );
    connect_active( *first );
    auto second = make_peer( "second via the proxy" );
    connect_active( *second );
    auto third = make_peer( "third via the proxy" );
    connect_active( *third );
    require_kept( *first );
    require_kept( *second );
  } );
}

/// A peer that rejects the node's hello with too_many_connections_from_host is redialed with the failure backoff,
/// not every peer_connection_retry_timeout (1 s here): after its k-th rejection the node waits over k seconds, up to
/// GRAPHENE_NET_MAX_HOST_LIMIT_REJECTIONS_COUNTED rejections; later ones grow the wait no further (another node behind
/// the same address may be what fills the peer's share for it). Another peer keeps relaying the refusing peer's
/// address, which runs the connect loop about once a second, so the retry delay rather than the loop's 10 s idle wait
/// sets when the node dials again
BOOST_AUTO_TEST_CASE( per_host_rejection_backs_off_test )
{
  start_node( R"("peer_connection_retry_timeout":1)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );

    const auto refusing_peer = [&]()
    {
      auto peer = make_peer( "refusing peer" );
      peer->on( hello_message_type, []( test_peer& self, const message& )
      {
        self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                                rejection_reason_code::too_many_connections_from_host, "rejected by the test" ) );
      } );
      return peer;
    };

    auto refusing = refusing_peer();
    const fc::ip::endpoint refusing_endpoint = refusing->listen();
    p2p().add_node( refusing_endpoint );
    std::vector< fc::time_point > dialed;
    const size_t counted = GRAPHENE_NET_MAX_HOST_LIMIT_REJECTIONS_COUNTED;
    for( size_t round = 0; round < counted + 3; ++round )
    {
      if( round > 0 )
      {
        refusing = refusing_peer();
        refusing->listen( refusing_endpoint.port() );
      }
      const fc::time_point deadline = fc::time_point::now() + fc::seconds( round + 10 );
      while( !refusing->connected() && fc::time_point::now() < deadline )
      {
        address_message relayed;
        relayed.addresses.emplace_back( refusing_endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                        peer_connection_direction::inbound, firewalled_state::not_firewalled );
        relay->send( relayed );
        fc::usleep( fc::milliseconds( 250 ) );
      }
      BOOST_REQUIRE_MESSAGE( refusing->connected(), "the node did not dial the refusing peer again, round " << round );
      dialed.push_back( refusing->connected_at() );
      require_closed_with( *refusing, "You rejected my connection request" );
      refusing.reset();
    }
    for( size_t k = 1; k < dialed.size(); ++k )
    {
      BOOST_CHECK_MESSAGE( dialed[ k ] - dialed[ k - 1 ] > fc::seconds( std::min( k, counted ) ),
                           "redialed " << ( dialed[ k ] - dialed[ k - 1 ] ).count() / 1000 << " ms after rejection " << k );
      // counted in full, the delay would be k + 1 seconds; the connect loop runs about once a second
      if( k > counted )
        BOOST_CHECK_MESSAGE( dialed[ k ] - dialed[ k - 1 ] < fc::milliseconds( ( counted + 1 ) * 1000 + 1500 ),
                             "redialed " << ( dialed[ k ] - dialed[ k - 1 ] ).count() / 1000 << " ms after rejection " << k );
    }
    require_kept( *relay );
  } );
}

/// Left at its default, the per-host limit (2) gives way to a peer dialing the node only up to half its desired
/// connections from one host: with a desired 3, none, also once the relax delay is over (0 here) and while the node
/// holds fewer than its desired connections. With loopback not exempt, the third peer from 127.0.0.1 is rejected with
/// too_many_connections_from_host, so one host dialing a restarted node first can't fill its slots
BOOST_AUTO_TEST_CASE( default_per_host_limit_holds_for_hellos_test )
{
  start_node( R"("desired_number_of_connections":3,"maximum_number_of_connections":5,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    std::vector< std::unique_ptr< test_peer > > peers;
    for( int i = 0; i < 2; ++i )
    {
      peers.push_back( make_peer( "peer " + std::to_string( i ) + " on the host" ) );
      connect_active( *peers.back() );
    }
    auto third = make_peer( "third on the host" );
    third->connect( node_endpoint() );
    require_rejected( *third, rejection_reason_code::too_many_connections_from_host );
    for( const auto& peer : peers )
      require_kept( *peer );
  } );
}

/// Left at its default, the per-host limit (2) gives way to peers dialing the node while it holds fewer than its desired
/// connections (8), up to their host's share of them (all 8 with one host) and half of them: nodes behind a NAT or on
/// a shared /48 reach it past the limit. So the third peer from 127.0.0.1 is accepted. Once 5 peers from 127.0.0.2
/// (exempt, so not limited) make up the desired 8, the fourth from 127.0.0.1 is rejected, though its host would still
/// be within its share (4 of 8 on 2 hosts) and half
BOOST_AUTO_TEST_CASE( default_per_host_limit_relaxed_for_hellos_test )
{
  start_node( R"("desired_number_of_connections":8,"maximum_number_of_connections":12,"host_limit_exempt_subnets":["127.0.0.2"],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    std::vector< std::unique_ptr< test_peer > > peers;
    for( int i = 0; i < 3; ++i )
    {
      peers.push_back( make_peer( "peer " + std::to_string( i ) + " on the host" ) );
      connect_active( *peers.back() );
    }
    std::vector< std::unique_ptr< test_peer > > others;
    for( int i = 0; i < 5; ++i )
    {
      others.push_back( make_peer( "peer " + std::to_string( i ) + " on the exempt host" ) );
      others.back()->connect( node_endpoint(), "127.0.0.2" );
      BOOST_REQUIRE_MESSAGE( others.back()->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    }
    auto fourth = make_peer( "fourth on the host" );
    fourth->connect( node_endpoint() );
    require_rejected( *fourth, rejection_reason_code::too_many_connections_from_host );
    for( const auto& peer : peers )
      require_kept( *peer );
    BOOST_CHECK_EQUAL( number_of_connections(), 8u );
  } );
}

/// A per-host limit set with p2p-max-connections-per-host is a hard limit: in the setup of
/// default_per_host_limit_relaxed_for_hellos_test, the third peer from 127.0.0.1 is rejected although the node holds
/// fewer than its desired connections and the host is under its share. (One set in p2p-parameters is one too, see
/// hello_over_per_host_limit_rejected_test.)
BOOST_AUTO_TEST_CASE( explicit_per_host_limit_not_relaxed_test )
{
  start_node( R"("desired_number_of_connections":8,"maximum_number_of_connections":12,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)", false,
              { config_line_t( { "p2p-max-connections-per-host", { "2" } } ) } );
  run( [&]()
  {
    auto first = make_peer( "first on the host" );
    connect_active( *first );
    auto second = make_peer( "second on the host" );
    connect_active( *second );
    auto third = make_peer( "third on the host" );
    third->connect( node_endpoint() );
    require_rejected( *third, rejection_reason_code::too_many_connections_from_host );
    require_kept( *first );
    require_kept( *second );
  } );
}

namespace
{
  /// Peers listening on @p count ports of @p host, each for one connection from the node; their endpoints go to @p endpoints
  std::vector< std::unique_ptr< test_peer > > listening_peers( p2p_protocol_fixture& fixture, const std::string& host, int count,
                                                               std::vector< fc::ip::endpoint >& endpoints )
  {
    std::vector< std::unique_ptr< test_peer > > peers;
    for( int i = 0; i < count; ++i )
    {
      peers.push_back( fixture.make_peer( "listening on " + host + " #" + std::to_string( i ) ) );
      endpoints.push_back( peers.back()->listen( 0, host ) );
    }
    return peers;
  }

  /// Makes the node learn @p endpoints from @p relay (not as add-node targets, which the per-host limit leaves alone)
  void relay_addresses( test_peer& relay, const std::vector< fc::ip::endpoint >& endpoints )
  {
    address_message relayed;
    for( const fc::ip::endpoint& endpoint : endpoints )
      relayed.addresses.emplace_back( endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                      peer_connection_direction::inbound, firewalled_state::not_firewalled );
    relay.send( relayed );
  }

  size_t count_connected( const std::vector< std::unique_ptr< test_peer > >& peers )
  {
    return std::count_if( peers.begin(), peers.end(), []( const std::unique_ptr< test_peer >& peer ) { return peer->accepted() && !peer->closed(); } );
  }
}

namespace
{
  /// A data directory for the node under test, emptied, with a p2p directory holding @p node_config as node_config.json
  /// unless it is null
  fc::path node_config_data_dir( const std::string& name, const fc::variant& node_config )
  {
    const fc::path data_dir = hive::utilities::temp_directory_path() / name;
    fc::remove_all( data_dir );
    fc::create_directories( data_dir / "p2p" );
    if( !node_config.is_null() )
      fc::json::save_to_file( node_config, data_dir / "p2p" / "node_config.json" );
    return data_dir;
  }

  /// node_config.json in @p data_dir, once it holds operator_set_values_only (as the node writes it); a null variant
  /// when it doesn't within reply_timeout
  fc::variant saved_node_config( const fc::path& data_dir )
  {
    const fc::path file = data_dir / "p2p" / "node_config.json";
    fc::variant saved;
    wait_until( [&]()
    {
      if( !fc::exists( file ) )
        return false;
      const fc::variant read = fc::json::from_file( file, fc::json::format_validation_mode::full );
      if( !read.is_object() || !read.get_object().contains( "operator_set_values_only" ) )
        return false;
      saved = read;
      return true;
    }, reply_timeout );
    return saved;
  }

  /// the keys of @p object, sorted
  std::vector< std::string > keys_of( const fc::variant_object& object )
  {
    std::vector< std::string > keys;
    for( const fc::variant_object::entry& entry : object )
      keys.push_back( entry.key() );
    std::sort( keys.begin(), keys.end() );
    return keys;
  }

  /// counts the warnings that a p2p-parameters key is unknown, naming the key no_such_parameter
  class unknown_parameter_catcher : public fc::appender
  {
  public:
    void log( const fc::log_message& m ) override
    {
      if( m.get_format().find( "Unknown p2p-parameters key" ) == std::string::npos )
        return;
      const fc::variant_object args = m.get_data();
      if( args.contains( "key" ) && args[ "key" ].as_string() == "no_such_parameter" )
        ++_count;
    }

    uint32_t count() const { return _count; }

  private:
    std::atomic< uint32_t > _count = 0;
  };
}

/// On a first start node_config.json gets the node's key and nothing else: the advanced node parameters given in
/// p2p-parameters apply to the run, and every other field keeps this build's default
BOOST_AUTO_TEST_CASE( node_config_saves_only_operator_set_values_test )
{
  const fc::path data_dir = node_config_data_dir( "p2p-protocol-fresh-node-config", fc::variant() );
  set_data_dir( data_dir.string() );
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_relax_delay":0)" );
  run( [&]()
  {
    // once a peer is taken up, the node has applied its parameters
    auto peer = make_peer( "peer" );
    connect_active( *peer );
    const fc::variant saved = saved_node_config( data_dir );
    BOOST_REQUIRE_MESSAGE( saved.is_object(), "the node wrote no node_config.json of its own" );
    BOOST_CHECK( ( keys_of( saved.get_object() ) == std::vector< std::string >{ "operator_set_values_only", "private_key" } ) );
    BOOST_CHECK( saved[ "private_key" ].as< fc::ecc::private_key >() != fc::ecc::private_key() );
    BOOST_CHECK_EQUAL( p2p().get_advanced_node_parameters().desired_number_of_connections, 4u );
  } );
}

/// A node_config.json as 1.28.8 and 1.28.9-rc2 write it, with their whole configuration: a value equal to their
/// default is taken as a default, one that differs (maximum_number_of_connections 150 here) as the operator's. The
/// node rewrites the file with the node key it held and the values the operator set only
BOOST_AUTO_TEST_CASE( released_node_config_defaults_not_kept_test )
{
  const fc::ecc::private_key key = fc::ecc::private_key::generate();
  fc::mutable_variant_object released;
  released( "listen_endpoint", "0.0.0.0:2001" )( "accept_incoming_connections", true )( "wait_if_endpoint_is_busy", true )
          ( "private_key", key )( "desired_number_of_connections", 20 )( "maximum_number_of_connections", 150 )
          ( "peer_connection_retry_timeout", 30 )( "peer_inactivity_timeout", 5 )( "peer_advertising_disabled", false )
          ( "maximum_number_of_blocks_to_handle_at_one_time", 200 )( "maximum_number_of_sync_blocks_to_prefetch", 20000 )
          ( "maximum_blocks_per_peer_during_syncing", 200 )( "active_ignored_request_timeout_microseconds", 6000000 );
  const fc::path data_dir = node_config_data_dir( "p2p-protocol-released-node-config", fc::variant( released ) );
  set_data_dir( data_dir.string() );
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "peer" );
    connect_active( *peer );
    const fc::variant saved = saved_node_config( data_dir );
    BOOST_REQUIRE_MESSAGE( saved.is_object(), "the node did not rewrite node_config.json" );
    BOOST_CHECK( ( keys_of( saved.get_object() ) == std::vector< std::string >{ "listen_endpoint", "maximum_number_of_connections",
      "operator_set_values_only", "private_key", "wait_if_endpoint_is_busy" } ) );
    BOOST_CHECK( saved[ "private_key" ].as< fc::ecc::private_key >() == key );
    BOOST_CHECK_EQUAL( saved[ "maximum_number_of_connections" ].as_uint64(), 150u );
    const node_configuration parameters = p2p().get_advanced_node_parameters();
    BOOST_CHECK_EQUAL( parameters.maximum_number_of_connections, 150u );
    BOOST_CHECK_EQUAL( parameters.desired_number_of_connections, node_configuration().desired_number_of_connections );
  } );
}

/// A per-host limit set in a node_config.json of this build, without relax_per_host_limit, is a hard limit, as one set
/// in p2p-parameters: in the setup of saved_per_host_limit_stays_relaxed_test, the node dials only 2 of the 5 peers on
/// 127.0.0.2
BOOST_AUTO_TEST_CASE( node_config_per_host_limit_is_hard_test )
{
  const fc::path data_dir = node_config_data_dir( "p2p-protocol-operator-node-config",
    fc::variant( fc::mutable_variant_object( "operator_set_values_only", true )( "maximum_connections_per_host", 2 ) ) );
  set_data_dir( data_dir.string() );
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    BOOST_REQUIRE( !p2p().get_advanced_node_parameters().relax_per_host_limit );
    std::vector< fc::ip::endpoint > endpoints;
    const auto peers = listening_peers( *this, "127.0.0.2", 5, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 2; }, reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( count_connected( peers ), 2u );
  } );
}

/// A key of p2p-parameters that is no node_configuration field is ignored with a warning naming it
BOOST_AUTO_TEST_CASE( unknown_p2p_parameter_warned_test )
{
  // with a logging config of its own, the fixture doesn't configure logging anew, which would drop the catcher
  set_logging_config( fc::logging_config() );
  const auto catcher = fc::shared_ptr< unknown_parameter_catcher >( new unknown_parameter_catcher() );
  fc::logger logger = fc::logger::get( DEFAULT_LOGGER );
  const fc::log_level level = logger.get_log_level();
  if( !logger.is_enabled( fc::log_level::warn ) )
    logger.set_log_level( fc::log_level::warn );
  logger.add_appender( catcher );
  BOOST_SCOPE_EXIT( &logger, &catcher, level ) { logger.remove_appender( catcher ); logger.set_log_level( level ); } BOOST_SCOPE_EXIT_END
  start_node( R"("no_such_parameter":1)" );
  BOOST_CHECK_EQUAL( catcher->count(), 1u );
  run( [&]() {} );
}

/// A node_config.json written with the whole configuration, as older builds did, holding only the per-host limit at
/// its default: the value is taken as the default, not as the operator's, so the limit stays relaxed. As in
/// default_per_host_limit_relaxed_for_few_hosts_test, the node dials 3 of 5 peers on 127.0.0.2 to reach its desired 4
BOOST_AUTO_TEST_CASE( saved_per_host_limit_stays_relaxed_test )
{
  const fc::path data_dir = hive::utilities::temp_directory_path() / "p2p-protocol-saved-node-config";
  fc::remove_all( data_dir );
  fc::create_directories( data_dir / "p2p" );
  fc::json::save_to_file( fc::mutable_variant_object( "maximum_connections_per_host", 2 ), data_dir / "p2p" / "node_config.json" );
  set_data_dir( data_dir.string() );
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    BOOST_REQUIRE_EQUAL( p2p().get_advanced_node_parameters().maximum_connections_per_host, 2u );
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< fc::ip::endpoint > endpoints;
    const auto peers = listening_peers( *this, "127.0.0.2", 5, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 3; }, reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
  } );
}

/// Candidates on 2 hosts only: a relay on 127.0.0.1 and 5 peers on 127.0.0.2. With the default per-host limit the
/// node dials 2 of the peers at once, and once host_limit_relax_delay (5 s here) has passed since it started, dials
/// past the limit until it holds its desired 4 connections, so 3 of the 5 peers
BOOST_AUTO_TEST_CASE( default_per_host_limit_relaxed_for_few_hosts_test )
{
  const fc::microseconds relax_delay = fc::seconds( 5 );
  const fc::time_point before_start = fc::time_point::now();
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":)" + std::to_string( relax_delay.to_seconds() ) );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< fc::ip::endpoint > endpoints;
    const auto peers = listening_peers( *this, "127.0.0.2", 5, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 2; }, reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 3; }, relax_delay + reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
    fc::time_point third_connected_at;
    for( const auto& peer : peers )
      if( peer->accepted() )
        third_connected_at = std::max( third_connected_at, peer->connected_at() );
    BOOST_CHECK_MESSAGE( third_connected_at >= before_start + relax_delay,
                         "dialed past the limit " << ( third_connected_at - before_start ).count() / 1000 << " ms after start" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( count_connected( peers ), 3u );
    BOOST_CHECK_EQUAL( number_of_connections(), 4u );
  } );
}

/// The same with p2p-max-connections-per-host = 2: the node stays at 2 connections to 127.0.0.2
BOOST_AUTO_TEST_CASE( explicit_per_host_limit_for_few_hosts_test )
{
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[])", false,
              { config_line_t( { "p2p-max-connections-per-host", { "2" } } ) } );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< fc::ip::endpoint > endpoints;
    const auto peers = listening_peers( *this, "127.0.0.2", 5, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 2; }, reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( count_connected( peers ), 2u );
    BOOST_CHECK_EQUAL( number_of_connections(), 3u );
  } );
}

namespace
{
  /**
   * Has @p fixture's node (desired 4, default per-host limit relaxed at once) fill its slots past the limit: a relay on
   * 127.0.0.1 tells it of 5 peers on 127.0.0.2, and it dials 3 of them. Returns those peers; the 3 it holds are @p held
   */
  std::vector< std::unique_ptr< test_peer > > fill_slots_past_host_limit( p2p_protocol_fixture& fixture, test_peer& relay,
                                                                          std::vector< test_peer* >& held )
  {
    std::vector< fc::ip::endpoint > endpoints;
    auto peers = listening_peers( fixture, "127.0.0.2", 5, endpoints );
    relay_addresses( relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( peers ) == 3; }, reply_timeout ),
                           "connected to " << count_connected( peers ) << " of the peers" );
    for( const auto& peer : peers )
      if( peer->accepted() && !peer->closed() )
        held.push_back( peer.get() );
    return peers;
  }

  /**
   * Requires exactly one of @p held (dialed at about the same time, so which one the node dialed last isn't known
   * here) to be closed to make room for a peer on another host, and the others to be kept
   */
  void require_one_gives_way( const std::vector< test_peer* >& held )
  {
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() {
      return std::any_of( held.begin(), held.end(), []( const test_peer* peer ) { return peer->closed(); } );
    }, reply_timeout ), "no connection over the limit gave way" );
    for( const test_peer* peer : held )
      if( peer->closed() )
      {
        p2p_protocol_fixture::require_closed_with( *peer, "making room for a peer on another host" );
        BOOST_CHECK( !peer->closing_message()->closing_due_to_error );
      }
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( std::count_if( held.begin(), held.end(), []( const test_peer* peer ) { return peer->closed(); } ), 1 );
  }
}

/// A connection held past the default per-host limit gives way to a peer on a new host: with a relay on 127.0.0.1 and
/// 3 peers the node dialed on 127.0.0.2 filling the desired 4, the node, told of a peer on 127.0.0.3, dials it past the
/// desired number, and once it is connected closes one of the 3 (the one dialed last, not as an error). The others are
/// kept, and the node holds 4 connections
BOOST_AUTO_TEST_CASE( relaxed_connection_gives_way_to_new_host_test )
{
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< test_peer* > held;
    const auto peers = fill_slots_past_host_limit( *this, *relay, held );
    BOOST_REQUIRE_EQUAL( held.size(), 3u );
    std::vector< fc::ip::endpoint > endpoints;
    const auto new_host = listening_peers( *this, "127.0.0.3", 1, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( new_host.front()->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                           "the node did not take up the peer on the new host" );
    require_one_gives_way( held );
    require_kept( *relay );
    BOOST_CHECK( !new_host.front()->closed() );
    BOOST_CHECK_EQUAL( number_of_connections(), 4u );
  } );
}

/// The same while a connection that never sends its hello is held open past the desired 4: the node still dials the
/// peer on the new host at once (in the connect loop pass the relayed address triggers), and one of the 3 gives way to it
BOOST_AUTO_TEST_CASE( relaxed_connection_gives_way_with_handshaking_connection_test )
{
  // long enough that the node does not close the silent connection during the test
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("peer_inactivity_timeout":60,"host_limit_relax_delay":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< test_peer* > held;
    const auto peers = fill_slots_past_host_limit( *this, *relay, held );
    BOOST_REQUIRE_EQUAL( held.size(), 3u );
    auto no_hello = make_peer( "silent after key exchange" );
    no_hello->hello().count = 0;
    no_hello->ignore( hello_message_type );
    no_hello->ignore( legacy_hello_message_type );
    no_hello->connect( node_endpoint() );
    BOOST_REQUIRE( wait_until( [&]() { return no_hello->connected(); }, reply_timeout ) );

    std::vector< fc::ip::endpoint > endpoints;
    const auto new_host = listening_peers( *this, "127.0.0.3", 1, endpoints );
    const fc::time_point relayed = fc::time_point::now();
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return new_host.front()->connected(); }, reply_timeout ),
                           "the node did not dial the peer on the new host" );
    BOOST_CHECK_MESSAGE( new_host.front()->connected_at() - relayed < fc::seconds( 5 ),
                         "dialed " << ( new_host.front()->connected_at() - relayed ).count() / 1000 << " ms after the address arrived" );
    BOOST_CHECK( !no_hello->closed() );
    require_one_gives_way( held );
    BOOST_CHECK( !new_host.front()->closed() );
  } );
}

/// A peer dialing the node takes no slot from a connection held past the default per-host limit: with a relay on
/// 127.0.0.1 and 3 peers the node dialed on 127.0.0.2 filling the desired 4, a peer from 127.0.0.3 dialing the node is
/// accepted (up to the maximum of 6), and none of the 3 is closed for it
BOOST_AUTO_TEST_CASE( relaxed_connection_kept_for_inbound_newcomer_test )
{
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":6,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< test_peer* > held;
    const auto peers = fill_slots_past_host_limit( *this, *relay, held );
    BOOST_REQUIRE_EQUAL( held.size(), 3u );
    auto newcomer = make_peer( "newcomer on a new host" );
    newcomer->connect( node_endpoint(), "127.0.0.3" );
    BOOST_REQUIRE_MESSAGE( newcomer->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the newcomer" );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( std::count_if( held.begin(), held.end(), []( const test_peer* peer ) { return peer->closed(); } ), 0 );
    require_kept( *newcomer );
    BOOST_CHECK_EQUAL( number_of_connections(), 5u );
  } );
}

namespace
{
  /// counts the warnings closing a connection over the per-host limit that name host_limit_exempt_subnets
  class give_way_hint_catcher : public fc::appender
  {
  public:
    void log( const fc::log_message& m ) override
    {
      const std::string format = m.get_format();
      if( format.find( "a connection over the per-host limit" ) != std::string::npos &&
          format.find( "host_limit_exempt_subnets" ) != std::string::npos )
        ++_count;
    }

    uint32_t count() const { return _count; }

  private:
    std::atomic< uint32_t > _count = 0;
  };
}

/// A connection over the default per-host limit that gives way comes from the host most inbound peers do, as behind a
/// proxy that rewrites source addresses: the warning that closes it names host_limit_exempt_subnets. 3 peers dial the
/// node from 127.0.0.1 (one past the limit, accepted while the node holds fewer than its desired 6), the first tells it
/// of peers on 127.0.0.3 to 127.0.0.5, which it dials, and of one on 127.0.0.6, which it dials past the desired 6; the
/// third peer from 127.0.0.1 gives way to it
BOOST_AUTO_TEST_CASE( give_way_on_shared_inbound_host_names_exemption_test )
{
  start_node( R"("desired_number_of_connections":6,"maximum_number_of_connections":8,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    const auto catcher = fc::shared_ptr< give_way_hint_catcher >( new give_way_hint_catcher() );
    fc::logger logger = fc::logger::get( "p2p" );
    const fc::log_level level = logger.get_log_level();
    if( !logger.is_enabled( fc::log_level::warn ) )
      logger.set_log_level( fc::log_level::warn );
    logger.add_appender( catcher );
    BOOST_SCOPE_EXIT( &logger, &catcher, level ) { logger.remove_appender( catcher ); logger.set_log_level( level ); } BOOST_SCOPE_EXIT_END

    std::vector< std::unique_ptr< test_peer > > inbound;
    for( int i = 0; i < 3; ++i )
    {
      inbound.push_back( make_peer( "peer " + std::to_string( i ) + " dialing from the shared host" ) );
      connect_active( *inbound.back() );
    }
    std::vector< std::unique_ptr< test_peer > > dialed;
    std::vector< fc::ip::endpoint > endpoints;
    for( const char* host : { "127.0.0.3", "127.0.0.4", "127.0.0.5" } )
      for( auto& peer : listening_peers( *this, host, 1, endpoints ) )
        dialed.push_back( std::move( peer ) );
    relay_addresses( *inbound.front(), endpoints );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return count_connected( dialed ) == 3; }, reply_timeout ),
                           "connected to " << count_connected( dialed ) << " of the peers on other hosts" );

    std::vector< fc::ip::endpoint > new_host_endpoints;
    const auto new_host = listening_peers( *this, "127.0.0.6", 1, new_host_endpoints );
    relay_addresses( *inbound.front(), new_host_endpoints );
    BOOST_REQUIRE_MESSAGE( new_host.front()->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                           "the node did not take up the peer on the new host" );
    BOOST_REQUIRE_MESSAGE( inbound.back()->wait_closed( reply_timeout ), "the newest peer from the shared host did not give way" );
    require_closed_with( *inbound.back(), "making room for a peer on another host" );
    BOOST_CHECK_EQUAL( catcher->count(), 1u );
  } );
}

/// As in relaxed_connection_gives_way_to_new_host_test, with a maximum of 4 connections, no more than the desired 4: the
/// node dials the peer on 127.0.0.3 one past the maximum, and once it is connected one of the 3 on 127.0.0.2 gives way,
/// back to 4 connections
BOOST_AUTO_TEST_CASE( relaxed_connection_gives_way_at_maximum_connections_test )
{
  start_node( R"("desired_number_of_connections":4,"maximum_number_of_connections":4,"host_limit_exempt_subnets":[],)"
              R"("host_limit_relax_delay":0)" );
  run( [&]()
  {
    auto relay = make_peer( "address relay" );
    connect_active( *relay );
    std::vector< test_peer* > held;
    const auto peers = fill_slots_past_host_limit( *this, *relay, held );
    BOOST_REQUIRE_EQUAL( held.size(), 3u );
    std::vector< fc::ip::endpoint > endpoints;
    const auto new_host = listening_peers( *this, "127.0.0.3", 1, endpoints );
    relay_addresses( *relay, endpoints );
    BOOST_REQUIRE_MESSAGE( new_host.front()->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                           "the node did not take up the peer on the new host" );
    require_one_gives_way( held );
    require_kept( *relay );
    BOOST_CHECK( !new_host.front()->closed() );
    BOOST_CHECK_EQUAL( number_of_connections(), 4u );
  } );
}

/// Category 2 (fallback), D9, D12: a block the node asked one peer for is fetched from another peer that
/// advertised it too when the first one doesn't deliver it: when it ignores the request (the other peer is asked
/// once GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS, 0.4 s, passes, before active_ignored_request_timeout, 2 s here, ends
/// the silent peer's connection), when it answers item_not_available (it is kept), and when it sends a copy whose
/// body doesn't match the header (it is disconnected, #999, and the block is fetched again from the other peer, #1001)
BOOST_AUTO_TEST_CASE( block_fallback_test )
{
  const fc::microseconds timeout = fc::seconds( 2 );
  const std::vector< block_ptr > chain = generate_chain( 8 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ) );
  run( [&]()
  {
    sync_node( chain, 5 );
    auto backup = connect_live_peer( "backup", chain );
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };

    auto silent = make_peer( "silent advertiser" );
    silent->ignore( fetch_items_message_type );
    connect_active( *silent );
    silent->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *silent, id( 6 ) ) != 0; }, reply_timeout ) );
    backup->advertise( block_message_type, { id( 6 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 6, timeout + fc::seconds( 1 + 10 ) ), "head is " << get_block_num() );
    BOOST_CHECK( silent->wait_closed( reply_timeout ) );
    BOOST_CHECK_EQUAL( times_requested( *backup, id( 6 ) ), 1u );
    const fc::microseconds asked_after = first_request_time( *backup, id( 6 ) ) - first_request_time( *silent, id( 6 ) );
    BOOST_CHECK_GE( asked_after.count(), fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS - 100 ).count() );
    BOOST_CHECK_LT( asked_after.count(), timeout.count() );

    auto empty_handed = make_peer( "empty-handed advertiser" );
    empty_handed->stop_withholding();
    connect_active( *empty_handed );
    empty_handed->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *empty_handed, id( 7 ) ) != 0; }, reply_timeout ) );
    backup->advertise( block_message_type, { id( 7 ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( 7 ), "head is " << get_block_num() );
    require_kept( *empty_handed );

    auto corrupting = make_peer( "corrupting advertiser" );
    corrupting->provide_blocks( { with_corrupted_body( chain[ 7 ] ) } );
    // the backup advertises the block while the corrupted copy is on its way, which comes before the backup is asked
    corrupting->answer_after( fetch_items_message_type, fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS / 2 ) );
    connect_active( *corrupting );
    corrupting->advertise( block_message_type, { id( 8 ) } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *corrupting, id( 8 ) ) != 0; }, reply_timeout ) );
    backup->advertise( block_message_type, { id( 8 ) } );
    require_closed_with( *corrupting, "body does not match its header" );
    BOOST_REQUIRE_MESSAGE( head_reaches( 8 ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain[ 7 ]->get_block_id() );
    BOOST_CHECK_EQUAL( times_requested( *backup, id( 8 ) ), 1u );
    require_kept( *backup );
  } );
}

/// A copy of a side-branch block at the node's head height whose body doesn't match its header doesn't end the
/// connection of the peer that sent it: the peer is demoted as a block source, and the block is fetched again from
/// another peer that advertised it. Above the head such a copy ends the connection (block_fallback_test)
BOOST_AUTO_TEST_CASE( body_mismatch_at_head_height_demotes_test )
{
  const std::vector< block_ptr > fork = generate_chain( 6, 6 );
  const std::vector< block_ptr > chain = generate_chain( 6 );
  BOOST_REQUIRE( fork[ 4 ]->get_block_id() == chain[ 4 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 5 ]->get_block_id() != chain[ 5 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, 6 );
    const block_id_type side_block = fork[ 5 ]->get_block_id();
    auto backup = connect_live_peer( "backup", fork );

    auto corrupting = make_peer( "relay of a corrupted side-branch block" );
    corrupting->provide_blocks( { with_corrupted_body( fork[ 5 ] ) } );
    // the backup advertises the block while the corrupted copy is on its way, which comes before the backup is asked
    corrupting->answer_after( fetch_items_message_type, fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS / 2 ) );
    connect_active( *corrupting );
    corrupting->advertise( block_message_type, { side_block } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *corrupting, side_block ) != 0; }, reply_timeout ) );
    backup->advertise( block_message_type, { side_block } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *backup, side_block ) != 0; }, reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]() { return get_block_reader().is_known_block( side_block ); }, reply_timeout ) );
    require_kept( *corrupting );
    BOOST_CHECK( peer_info( *corrupting )[ "block_fetching_deprioritized" ].as_bool() );
    BOOST_CHECK_EQUAL( times_requested( *corrupting, side_block ), 1u );
    BOOST_CHECK_EQUAL( times_requested( *backup, side_block ), 1u );
    BOOST_CHECK( head_block_id() == chain[ 5 ]->get_block_id() );
    require_kept( *backup );
  } );
}

/// D11, category 2 (breakers) (T): a requested block that fails validation ends the sender's connection, and so
/// does one whose body doesn't match its header, until GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT and
/// GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT (5 each) such disconnects happened within the breaker
/// window (60 s): the next sender is kept, as so many bad peers suggest a problem of the node's own. Once the
/// node's head has not advanced for GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC (60 s), the kept senders are
/// disconnected after all. The intervals are hard-coded, so the case takes over a minute.
BOOST_AUTO_TEST_CASE( disconnect_breakers_test )
{
  const std::vector< block_ptr > chain = generate_chain( 6 );
  start_node();
  run( [&]()
  {
    sync_node( chain, 5 );
    // the node saw its head advance at the latest now
    const fc::time_point head_advanced = fc::time_point::now();
    // returns the sender the tripped breaker keeps
    const auto trip_breaker = [&]( const block_ptr& bad, const std::string& reason, uint32_t breaker_count )
    {
      std::vector< std::unique_ptr< test_peer > > senders;
      for( uint32_t i = 0; i <= breaker_count; ++i )
        BOOST_TEST_CONTEXT( reason << ", sender " << i )
        {
          senders.push_back( make_peer( "bad block sender" ) );
          test_peer& peer = *senders.back();
          // each sender gets its own copy, not after its parent (so it fails when applied) and each at another time,
          // so each block has another id
          const block_ptr copy = bad ? bad : with_timestamp( chain[ 5 ],
            chain[ 4 ]->get_block_header().timestamp - HIVE_BLOCK_INTERVAL * i, init_account_priv_key );
          peer.provide_blocks( { copy } );
          connect_active( peer );
          peer.advertise( block_message_type, { copy->get_block_id() } );
          // one sender at a time, so the breaker trips at a known one
          BOOST_REQUIRE( wait_until( [&]() { return times_requested( peer, copy->get_block_id() ) != 0; }, reply_timeout ) );
          if( i < breaker_count )
            require_closed_with( peer, reason );
          else
            require_kept( peer );
        }
      return std::move( senders.back() );
    };
    auto kept_invalid = trip_breaker( nullptr, "deemed to be invalid", GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT );
    auto kept_mismatch = trip_breaker( with_corrupted_body( chain[ 5 ] ), "body does not match its header",
                                       GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT );
    BOOST_CHECK_EQUAL( get_block_num(), 5u );

    const fc::time_point due = head_advanced + fc::seconds( GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC );
    for( test_peer* kept : { kept_invalid.get(), kept_mismatch.get() } )
    {
      // the node checks once a second; the slack is for a loaded host
      BOOST_REQUIRE( wait_until( [&]() { return bool( kept->closing_message() ); }, due - fc::time_point::now() + fc::seconds( 1 + 10 ) ) );
      require_closed_with( *kept, "our chain has made no progress since" );
      BOOST_CHECK_GE( ( kept->received( closing_connection_message_type ).front().time - head_advanced ).count(),
                      fc::seconds( GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC - 1 ).count() );
    }
  } );
}

/// Category 2 (crossed duplicates): the node dials a peer while the same peer identity (node id) connects to it
/// from another endpoint; exactly one of the two connections survives (#932). Of the two ends, the one with the
/// lower id rejects the second hello it gets as already_connected. When that is the peer, the node accepts both
/// hellos and leaves the choice to it; the two test peers play that part of a real node.
BOOST_AUTO_TEST_CASE( crossed_duplicate_connections_test )
{
  start_node();
  run( [&]()
  {
    node_id_t node_id;
    {
      auto probe = make_peer( "probe" );
      connect_active( *probe );
      node_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    // ids compare bytewise: the next and the previous number order after and before the node's id
    node_id_t higher = node_id;
    for( size_t i = sizeof( higher.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( higher.data[ i ] ) == 0; )
      ;
    node_id_t lower = node_id;
    for( size_t i = sizeof( lower.data ); i-- > 0 && reinterpret_cast< unsigned char& >( lower.data[ i ] )-- == 0; )
      ;
    BOOST_REQUIRE( lower < node_id && node_id < higher );

    std::vector< std::unique_ptr< test_peer > > survivors;
    for( const node_id_t& id : { lower, higher } )
      BOOST_TEST_CONTEXT( ( id < node_id ? "lower" : "higher" ) << " id than the node's" )
      {
        auto dialed = make_peer( "dialed identity" );
        dialed->hello().node_id = id;
        auto dialing = make_peer( "dialing identity" );
        dialing->hello().node_id = id;
        dialing->hello().key = dialed->key();
        // both peers live on the peer thread, so the node's hellos reach them one at a time
        auto hellos_accepted = std::make_shared< int >( 0 );
        const bool peer_chooses = id < node_id;
        for( test_peer* peer : { dialed.get(), dialing.get() } )
          peer->on( hello_message_type, [hellos_accepted, peer_chooses]( test_peer& self, const message& m )
          {
            if( peer_chooses && *hellos_accepted != 0 )
              self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                                      rejection_reason_code::already_connected, "already connected" ) );
            else
            {
              ++*hellos_accepted;
              self.answer( m );
            }
          } );
        const size_t before = number_of_connections();
        p2p().add_node( dialed->listen() );
        dialing->connect( node_endpoint() );
        BOOST_REQUIRE( wait_until( [&]() { return dialed->connected(); }, fc::seconds( 30 ) ) );
        BOOST_REQUIRE( wait_until( [&]() { return dialed->closed() || dialing->closed(); }, reply_timeout ) );
        fc::usleep( quiet_period );
        BOOST_CHECK_EQUAL( int( dialed->closed() ) + int( dialing->closed() ), 1 );
        BOOST_CHECK_EQUAL( number_of_connections(), before + 1 );
        test_peer& survivor = dialed->closed() ? *dialing : *dialed;
        BOOST_CHECK( survivor.accepted() );
        survivors.push_back( dialed->closed() ? std::move( dialing ) : std::move( dialed ) );
      }
  } );
}

/// Category 2 (address exchange): endpoints a peer sends in an address message go to the node's peer database,
/// so the node dials them. Asked for addresses, the node lists the active peers it can name an endpoint for: an
/// inbound peer that says where it listens, but not one that doesn't (firewalled).
BOOST_AUTO_TEST_CASE( address_exchange_test )
{
  start_node();
  run( [&]()
  {
    auto advertised = make_peer( "advertised peer" );
    const fc::ip::endpoint advertised_endpoint = advertised->listen();

    // the informant says it listens; nothing has to answer there for the node to list it
    fc::tcp_server informant_server;
    informant_server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
    auto informant = make_peer( "informant" );
    informant->hello().inbound_port = informant_server.get_local_endpoint().port();
    connect_active( *informant );
    auto firewalled = make_peer( "firewalled peer" );
    connect_active( *firewalled );

    address_message addresses;
    addresses.addresses.emplace_back( advertised_endpoint, fc::time_point_sec( fc::time_point::now() ), fc::microseconds(), advertised->node_id(),
                                      peer_connection_direction::outbound, firewalled_state::not_firewalled );
    informant->send( addresses );
    BOOST_REQUIRE_MESSAGE( advertised->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the advertised peer" );

    auto asking = make_peer( "asking peer" );
    connect_active( *asking );
    const address_message reply = request< address_message >( *asking, address_request_message() );
    const auto lists = [&]( const node_id_t& id ) -> fc::optional< address_info >
    {
      for( const address_info& a : reply.addresses )
        if( a.node_id == id )
          return a;
      return {};
    };
    const fc::optional< address_info > informant_address = lists( informant->node_id() );
    BOOST_REQUIRE( informant_address );
    BOOST_CHECK( informant_address->remote_endpoint == fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), informant_server.get_local_endpoint().port() ) );
    BOOST_CHECK_EQUAL( static_cast< int >( informant_address->firewalled.value ), static_cast< int >( firewalled_state::not_firewalled ) );
    const fc::optional< address_info > advertised_address = lists( advertised->node_id() );
    BOOST_REQUIRE( advertised_address );
    BOOST_CHECK( advertised_address->remote_endpoint == advertised_endpoint );
    BOOST_CHECK( !lists( firewalled->node_id() ) );
    BOOST_CHECK( !lists( asking->node_id() ) );
  } );
}

/// Of an address message the node takes GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE addresses, and from one peer at most
/// GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE in a minute; the rest it ignores, and keeps the connection. Of those
/// taken its peer database holds the share of the peer's group (the peer exempt from the per-host limit as it is on
/// loopback), the newest, keeping the records of the connected peer and of an add-node target
BOOST_AUTO_TEST_CASE( address_messages_over_the_caps_test )
{
  start_node();
  run( [&]()
  {
    fc::ip::endpoint configured;
    {
      fc::tcp_server server;
      server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
      configured = server.get_local_endpoint();
    }
    p2p().add_node( configured );

    fc::tcp_server relay_server;
    relay_server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
    auto relay = make_peer( "peer sending more addresses than taken" );
    relay->hello().inbound_port = relay_server.get_local_endpoint().port();
    connect_active( *relay );
    const fc::ip::endpoint relay_endpoint( fc::ip::address( "127.0.0.1" ), relay_server.get_local_endpoint().port() );

    // loopback addresses nobody listens at, which the node takes from a peer on loopback
    const auto offered_endpoints = []( uint32_t first, uint32_t count )
    {
      std::vector< fc::ip::endpoint > endpoints;
      for( uint32_t i = 0; i < count; ++i )
        endpoints.emplace_back( fc::ip::address( uint32_t( 0x7f020000 + first + i ) ), 40000 );
      return endpoints;
    };
    const auto offer = []( const std::vector< fc::ip::endpoint >& endpoints )
    {
      address_message message;
      for( const fc::ip::endpoint& endpoint : endpoints )
        message.addresses.emplace_back( endpoint, fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                        peer_connection_direction::inbound, firewalled_state::not_firewalled );
      return message;
    };
    const auto known = [&]()
    {
      std::set< fc::ip::endpoint > endpoints;
      for( const potential_peer_record& record : p2p().get_potential_peers() )
        endpoints.insert( record.endpoint );
      return endpoints;
    };

    const uint32_t cap = GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE;
    const uint32_t over = 500;
    const std::vector< fc::ip::endpoint > first = offered_endpoints( 0, cap + over );
    const std::vector< fc::ip::endpoint > second = offered_endpoints( cap + over, cap + over );
    const fc::time_point first_sent = fc::time_point::now();
    relay->send( offer( first ) );
    BOOST_REQUIRE( wait_until( [&]() { return known().count( first[ cap - 1 ] ) != 0; }, reply_timeout ) );
    relay->send( offer( second ) );
    BOOST_REQUIRE( wait_until( [&]() { return known().count( second[ cap - 1 ] ) != 0; }, reply_timeout ) );

    const std::set< fc::ip::endpoint > stored = known();
    size_t from_relay = 0;
    for( const potential_peer_record& record : p2p().get_potential_peers() )
      from_relay += record.source && *record.source == fc::ip::address( "127.0.0.1" ) && !is_verified( record ) ? 1 : 0;
    BOOST_CHECK_EQUAL( from_relay, size_t( GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE ) );
    BOOST_CHECK( stored.count( second[ cap - 1 ] ) );
    BOOST_CHECK( stored.count( configured ) );
    BOOST_CHECK( stored.count( relay_endpoint ) );
    for( uint32_t i = cap; i < cap + over; ++i )
    {
      BOOST_CHECK( !stored.count( first[ i ] ) );
      BOOST_CHECK( !stored.count( second[ i ] ) );
    }

    // the minute's share is taken: a third message in it adds nothing
    const std::vector< fc::ip::endpoint > third = offered_endpoints( 2 * ( cap + over ), 10 );
    relay->send( offer( third ) );
    require_kept( *relay );
    if( fc::time_point::now() - first_sent < fc::seconds( 50 ) )
      for( const fc::ip::endpoint& endpoint : third )
        BOOST_CHECK( !known().count( endpoint ) );
    else
      BOOST_TEST_MESSAGE( "the minute passed before the third message was checked" );
    BOOST_CHECK( node_lists( *relay ) );
  } );
}

/// With loopback not exempt from the per-host limit, the addresses two peers in one /24 (127.0.0.2 and 127.0.0.3) give
/// take at most GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE places in the peer database between them, those given last
/// taking the places of those given first; both connections are kept
BOOST_AUTO_TEST_CASE( addresses_from_one_source_keep_to_its_share_test )
{
  start_node( R"("host_limit_exempt_subnets":[])" );
  run( [&]()
  {
    const uint32_t share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE;
    auto first_relay = make_peer( "peer at 127.0.0.2 giving addresses" );
    first_relay->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE_MESSAGE( first_relay->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    auto second_relay = make_peer( "peer at 127.0.0.3 giving addresses" );
    second_relay->connect( node_endpoint(), "127.0.0.3" );
    BOOST_REQUIRE_MESSAGE( second_relay->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );

    // loopback addresses nobody listens at, which the node takes from a peer on loopback
    const auto offer = []( uint32_t first, uint32_t count )
    {
      address_message message;
      for( uint32_t i = 0; i < count; ++i )
        message.addresses.emplace_back( fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f030000 + first + i ) ), 40000 ),
                                        fc::time_point::now(), fc::microseconds( 0 ), node_id_t(),
                                        peer_connection_direction::inbound, firewalled_state::not_firewalled );
      return message;
    };
    const auto offered_stored = [&]()
    {
      size_t count = 0;
      for( const potential_peer_record& record : p2p().get_potential_peers() )
        count += record.endpoint.get_address().is_ipv4() && ( uint32_t( record.endpoint.get_address() ) & 0xFFFF0000u ) == 0x7f030000u ? 1 : 0;
      return count;
    };
    const auto last_of = []( uint32_t first, uint32_t count )
    {
      return fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f030000 + first + count - 1 ) ), 40000 );
    };

    const uint32_t given = 3 * share;
    first_relay->send( offer( 0, given ) );
    BOOST_REQUIRE( wait_until( [&]() { return record_of( p2p(), last_of( 0, given ) ).valid(); }, reply_timeout ) );
    second_relay->send( offer( given, given ) );
    BOOST_REQUIRE( wait_until( [&]() { return record_of( p2p(), last_of( given, given ) ).valid(); }, reply_timeout ) );

    // the relays' own records, if any, are of that source too
    BOOST_CHECK_LE( offered_stored(), size_t( share ) );
    BOOST_CHECK_GE( offered_stored(), size_t( share - 2 ) );
    BOOST_CHECK( !record_of( p2p(), last_of( 0, given ) ) );
    const fc::optional< potential_peer_record > last = record_of( p2p(), last_of( given, given ) );
    BOOST_REQUIRE( last );
    BOOST_CHECK( last->source && *last->source == fc::ip::address( "127.0.0.3" ) );
    require_kept( *first_relay );
    require_kept( *second_relay );
    BOOST_CHECK( node_lists( *first_relay ) );
    BOOST_CHECK( node_lists( *second_relay ) );
  } );
}

/// The addresses a peer exempt from the per-host limit gives (loopback is by default) take at most
/// GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE places in the peer database, the share of its address's group, as any
/// other peer's; the connection is kept
BOOST_AUTO_TEST_CASE( addresses_from_an_exempt_peer_keep_to_its_share_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE;
    auto relay = make_peer( "exempt peer at 127.0.0.2 giving addresses" );
    relay->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE_MESSAGE( relay->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );

    const uint32_t given = 3 * share;
    address_message message;
    for( uint32_t i = 0; i < given; ++i )
      message.addresses.emplace_back( fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f040000 + i ) ), 40000 ), fc::time_point::now(),
                                      fc::microseconds( 0 ), node_id_t(), peer_connection_direction::inbound, firewalled_state::not_firewalled );
    relay->send( message );
    const fc::ip::endpoint last( fc::ip::address( uint32_t( 0x7f040000 + given - 1 ) ), 40000 );
    BOOST_REQUIRE( wait_until( [&]() { return record_of( p2p(), last ).valid(); }, reply_timeout ) );

    size_t stored = 0;
    for( const potential_peer_record& record : p2p().get_potential_peers() )
      if( record.endpoint.get_address().is_ipv4() && ( uint32_t( record.endpoint.get_address() ) & 0xFFFF0000u ) == 0x7f040000u )
      {
        ++stored;
        BOOST_CHECK( record.source && *record.source == fc::ip::address( "127.0.0.2" ) );
      }
    BOOST_CHECK_LE( stored, size_t( share ) );
    BOOST_CHECK_GE( stored, size_t( share - 1 ) );
    BOOST_CHECK( !record_of( p2p(), fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f040000 ) ), 40000 ) ) );
    require_kept( *relay );
  } );
}

/// The addresses an add-node target the node dialed gives, more than GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE and
/// GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK, are all stored, with no source: a node bootstrapping from one
/// seed keeps what it is given
BOOST_AUTO_TEST_CASE( addresses_from_a_configured_seed_keep_to_no_share_test )
{
  start_node();
  run( [&]()
  {
    auto seed = make_peer( "add-node target giving addresses" );
    const fc::ip::endpoint seed_endpoint = seed->listen();
    p2p().add_node( seed_endpoint );
    BOOST_REQUIRE_MESSAGE( seed->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );

    const uint32_t given = 3 * GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK / 2;
    static_assert( 3 * GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK / 2 > GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE, "past both shares" );
    address_message message;
    for( uint32_t i = 0; i < given; ++i )
      message.addresses.emplace_back( fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f050000 + i ) ), 40000 ), fc::time_point::now(),
                                      fc::microseconds( 0 ), node_id_t(), peer_connection_direction::inbound, firewalled_state::not_firewalled );
    seed->send( message );
    const fc::ip::endpoint last( fc::ip::address( uint32_t( 0x7f050000 + given - 1 ) ), 40000 );
    BOOST_REQUIRE( wait_until( [&]() { return record_of( p2p(), last ).valid(); }, reply_timeout ) );

    size_t stored = 0;
    for( const potential_peer_record& record : p2p().get_potential_peers() )
      if( record.endpoint.get_address().is_ipv4() && ( uint32_t( record.endpoint.get_address() ) & 0xFFFF0000u ) == 0x7f050000u )
      {
        ++stored;
        BOOST_CHECK( !record.source );
      }
    BOOST_CHECK_EQUAL( stored, size_t( given ) );
    require_kept( *seed );
  } );
}

/// A seed node down at start, its peer database full of verified records loaded from peers.json, is kept: its record
/// and its failed dial are stored, and the node dials it again once it listens
BOOST_AUTO_TEST_CASE( seed_down_at_start_kept_in_full_database_and_redialed_test )
{
  const uint32_t retry = 2;
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const fc::path data_dir = hive::utilities::temp_directory_path() / "p2p-protocol-full-peer-database";
  fc::remove_all( data_dir );
  fc::create_directories( data_dir / "p2p" );
  {
    // loopback endpoints nobody listens at, dialed just now, so the connect loop leaves them alone for the case
    std::vector< potential_peer_record > records;
    for( uint32_t i = 0; i < bound; ++i )
    {
      potential_peer_record record( fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f090000 + i ) ), 40000 ), fc::time_point::now(),
                                    last_connection_failed );
      record.last_connection_attempt_time = fc::time_point::now();
      record.last_failed_time = record.last_connection_attempt_time;
      record.number_of_successful_connection_attempts = 1;
      record.number_of_failed_connection_attempts = 1000;
      record_verified_connection( record );
      records.push_back( record );
    }
    fc::json::save_to_file( records, data_dir / "p2p" / "peers.json" );
  }
  set_data_dir( data_dir.string() );
  start_node( R"("peer_connection_retry_timeout":)" + std::to_string( retry ) );
  run( [&]()
  {
    BOOST_REQUIRE_EQUAL( p2p().get_potential_peers().size(), size_t( bound ) );
    fc::ip::endpoint seed;
    {
      fc::tcp_server server;
      server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
      seed = server.get_local_endpoint();
    }
    p2p().add_node( seed );
    BOOST_REQUIRE_MESSAGE( record_of( p2p(), seed ), "the seed's record was not stored" );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), seed );
      return record && record->number_of_failed_connection_attempts != 0;
    }, fc::seconds( 30 ) ), "the seed's failed dial was not stored" );
    BOOST_CHECK_EQUAL( p2p().get_potential_peers().size(), size_t( bound ) );

    auto listening = make_peer( "seed listening now" );
    listening->listen( seed.port() );
    BOOST_REQUIRE_MESSAGE( listening->wait_for( fetch_blockchain_item_ids_message_type,
                                                fc::seconds( 4 * retry + GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC + 10 ) ),
                           "the node did not dial the seed again" );
    BOOST_CHECK( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), seed );
      return record && is_verified( *record );
    }, reply_timeout ) );
  } );
}

/// Endpoints no peer may give the node, or not one at the peer's address, are stored from no address message and
/// recorded or passed on under no hello: here from a peer on loopback, port 0, 0.0.0.0/8, 100.64.0.0/10, 240.0.0.0/4,
/// IPv4-compatible and translated addresses, and a private one; a loopback one from it is stored. A peer saying it
/// listens at another address is passed on to no one
BOOST_AUTO_TEST_CASE( refused_endpoints_not_taken_from_peers_test )
{
  start_node();
  run( [&]()
  {
    auto relay = make_peer( "peer relaying endpoints it may not give" );
    connect_active( *relay );
    const std::vector< fc::ip::endpoint > refused = {
      fc::ip::endpoint( fc::ip::address( "127.0.0.3" ), 0 ), fc::ip::endpoint( fc::ip::address( "0.1.2.3" ), 2001 ),
      fc::ip::endpoint( fc::ip::address( "100.64.0.1" ), 2001 ), fc::ip::endpoint( fc::ip::address( "240.0.0.1" ), 2001 ),
      fc::ip::endpoint( fc::ip::address( "::7f00:3" ), 2001 ), fc::ip::endpoint( fc::ip::address( "64:ff9b::7f00:3" ), 2001 ),
      fc::ip::endpoint( fc::ip::address( "2002:7f00:3::1" ), 2001 ), fc::ip::endpoint( fc::ip::address( "10.0.0.5" ), 2001 ) };
    const fc::ip::endpoint taken( fc::ip::address( "127.0.0.3" ), 2001 );
    address_message addresses;
    for( const fc::ip::endpoint& endpoint : refused )
      addresses.addresses.emplace_back( endpoint, fc::time_point_sec( fc::time_point::now() ), fc::microseconds(), made_up_node_id( 1 ),
                                        peer_connection_direction::outbound, firewalled_state::not_firewalled );
    addresses.addresses.emplace_back( taken, fc::time_point_sec( fc::time_point::now() ), fc::microseconds(), made_up_node_id( 2 ),
                                      peer_connection_direction::outbound, firewalled_state::not_firewalled );
    relay->send( addresses );
    BOOST_REQUIRE( wait_until( [&]() { return record_of( p2p(), taken ).valid(); }, reply_timeout ) );
    for( const fc::ip::endpoint& endpoint : refused )
      BOOST_CHECK_MESSAGE( !record_of( p2p(), endpoint ), std::string( endpoint ) );

    const fc::ip::endpoint claimed( fc::ip::address( "10.0.0.5" ), 2002 );
    auto claiming = make_peer( "peer saying it listens at a private address" );
    claiming->hello().inbound_address = claimed.get_address();
    claiming->hello().inbound_port = claimed.port();
    connect_active( *claiming );
    auto asking = make_peer( "asking peer" );
    connect_active( *asking );
    const address_message reply = request< address_message >( *asking, address_request_message() );
    BOOST_CHECK( std::none_of( reply.addresses.begin(), reply.addresses.end(), [&]( const address_info& a ) { return a.node_id == claiming->node_id(); } ) );
    BOOST_CHECK( !record_of( p2p(), claimed ) );
  } );
}

/// A peer connecting from another host than the one of the endpoint it says it listens at changes nothing in the
/// record of that endpoint, whether it rejects the node's hello, completes the handshake or leaves; a peer at the
/// endpoint it names is recorded under it
BOOST_AUTO_TEST_CASE( claimed_endpoint_of_another_node_changes_no_record_test )
{
  start_node();
  run( [&]()
  {
    auto dialed = make_peer( "dialed peer" );
    const fc::ip::endpoint dialed_endpoint = dialed->listen();
    p2p().add_node( dialed_endpoint );
    BOOST_REQUIRE_MESSAGE( dialed->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the peer" );
    BOOST_REQUIRE( wait_until( [&]()
    {
      const fc::optional< potential_peer_record > record = record_of( p2p(), dialed_endpoint );
      return record && record->last_connection_disposition == last_connection_succeeded;
    }, reply_timeout ) );
    const potential_peer_record before = *record_of( p2p(), dialed_endpoint );

    auto rejecting = make_peer( "peer rejecting under the dialed peer's endpoint" );
    rejecting->hello().inbound_address = dialed_endpoint.get_address();
    rejecting->hello().inbound_port = dialed_endpoint.port();
    reject_hello_of_node( *rejecting, rejection_reason_code::not_accepting_connections );
    rejecting->connect( node_endpoint(), "127.0.0.2" );
    require_closed_with( *rejecting, "You rejected my connection request" );

    auto leaving = make_peer( "peer connecting under the dialed peer's endpoint" );
    leaving->hello().inbound_address = dialed_endpoint.get_address();
    leaving->hello().inbound_port = dialed_endpoint.port();
    leaving->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE( leaving->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
    leaving->tell_head( head_block_id() );
    BOOST_REQUIRE( wait_until( [&]() { return leaving->node_considers_us_in_sync(); }, reply_timeout ) );
    leaving->close();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 1 && inactive_connections() == 0; }, reply_timeout ) );

    const potential_peer_record after = *record_of( p2p(), dialed_endpoint );
    BOOST_CHECK_EQUAL( after.number_of_failed_connection_attempts, before.number_of_failed_connection_attempts );
    BOOST_CHECK( after.last_connection_disposition == before.last_connection_disposition );
    BOOST_CHECK( after.last_failed_time == before.last_failed_time );
    BOOST_CHECK_EQUAL( after.last_error.valid(), before.last_error.valid() );
    BOOST_CHECK( node_lists( *dialed ) );

    fc::tcp_server honest_server;
    honest_server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.2" ), 0 ) );
    const fc::ip::endpoint honest_endpoint = honest_server.get_local_endpoint();
    auto honest = make_peer( "peer at the endpoint it names" );
    honest->hello().inbound_port = honest_endpoint.port();
    honest->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE( honest->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
    BOOST_CHECK( wait_until( [&]() { return record_of( p2p(), honest_endpoint ).valid(); }, reply_timeout ) );
  } );
}

/// Category 2 (firewall check): a peer that asks the node to check whether it is reachable is answered
/// unable_to_check while no other peer could do the check; once another peer is connected, the node forwards
/// the check to it and relays its answer
BOOST_AUTO_TEST_CASE( firewall_check_forwarding_test )
{
  start_node();
  run( [&]()
  {
    // it says it listens: the node has no endpoint at port 0 checked
    fc::tcp_server asking_server;
    asking_server.listen( fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ) );
    auto asking = make_peer( "peer asking to be checked" );
    asking->hello().inbound_port = asking_server.get_local_endpoint().port();
    connect_active( *asking );
    check_firewall_reply_message reply = request< check_firewall_reply_message >( *asking, check_firewall_message() );
    BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::unable_to_check ) );

    auto checker = make_peer( "checking peer" );
    checker->on( check_firewall_message_type, []( test_peer& self, const message& m )
    {
      const check_firewall_message check = m.as< check_firewall_message >();
      check_firewall_reply_message answer;
      answer.node_id = check.node_id;
      answer.endpoint_checked = check.endpoint_to_check;
      answer.result = firewall_check_result::connection_successful;
      self.send( answer );
    } );
    connect_active( *checker );
    reply = request< check_firewall_reply_message >( *asking, check_firewall_message() );
    BOOST_REQUIRE_EQUAL( checker->count( check_firewall_message_type ), 1u );
    const check_firewall_message forwarded = checker->received_as< check_firewall_message >().front();
    BOOST_CHECK( forwarded.node_id == asking->node_id() );
    BOOST_CHECK( forwarded.endpoint_to_check.get_address() == asking->endpoint().get_address() );
    BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::connection_successful ) );
    BOOST_CHECK( reply.endpoint_checked == forwarded.endpoint_to_check );
  } );
}

/// Category 2 (firewall check, T): a peer that sent no hello, or whose hello named the zero node id (rejected), has
/// the node dial nothing. For a peer whose hello it accepted the node does one test dial at a time, and
/// GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS at a time for all peers asking, answering the other requests unable_to_check.
/// A test dial is no connection of the node's (not handshaking, not listed) and leaves no record; one the dialed node
/// doesn't take through the key exchange is closed GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC after it started and
/// answered unable_to_connect
BOOST_AUTO_TEST_CASE( firewall_check_dials_bounded_test )
{
  // longer than a test dial takes, so only its own deadline ends it
  start_node( R"("peer_inactivity_timeout":60)" );
  run( [&]()
  {
    silent_listener target( peer_thread, "0.0.0.0" );
    const auto target_at = [&]( uint32_t host ) { return fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f000000 + host ) ), target.port() ); };
    const auto result_of = []( const check_firewall_reply_message& reply ) { return static_cast< int >( reply.result.value ); };

    auto zero_id = make_peer( "peer naming the zero node id" );
    zero_id->hello().node_id = node_id_t();
    zero_id->connect( node_endpoint() );
    zero_id->send( check_of( target_at( 1 ), made_up_node_id( 1 ) ) );
    require_rejected( *zero_id, rejection_reason_code::invalid_hello_message );
    {
      auto no_hello = make_peer( "peer sending no hello" );
      no_hello->hello().count = 0;
      no_hello->connect( node_endpoint() );
      no_hello->send( check_of( target_at( 1 ), made_up_node_id( 1 ) ) );
      fc::usleep( quiet_period );
    }
    BOOST_CHECK_EQUAL( target.accepted(), 0u );
    BOOST_REQUIRE( wait_until( [&]() { return inactive_connections() == 0; }, reply_timeout ) );

    auto asking = make_peer( "peer asking for many checks" );
    connect_active( *asking );
    BOOST_REQUIRE( wait_until( [&]() { return inactive_connections() == 0; }, reply_timeout ) );
    const uint32_t requests = 200;
    const fc::time_point asked = fc::time_point::now();
    for( uint32_t i = 0; i < requests; ++i )
      asking->send( check_of( target_at( 2 + i ), made_up_node_id( i ) ) );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return target.accepted() != 0; }, reply_timeout ), "the node dialed nothing" );
    BOOST_CHECK_EQUAL( connections_in( "handshaking" ), 0u );
    BOOST_CHECK_EQUAL( number_of_connections(), 1u );
    BOOST_REQUIRE( asking->wait_for( check_firewall_reply_message_type, reply_timeout, requests ) );
    BOOST_CHECK_EQUAL( target.accepted(), 1u );
    size_t unable_to_check = 0;
    for( const received_message& r : asking->received( check_firewall_reply_message_type ) )
    {
      const check_firewall_reply_message reply = r.msg.as< check_firewall_reply_message >();
      if( result_of( reply ) == static_cast< int >( firewall_check_result::unable_to_check ) )
        ++unable_to_check;
      else
      {
        BOOST_CHECK_EQUAL( result_of( reply ), static_cast< int >( firewall_check_result::unable_to_connect ) );
        BOOST_CHECK_GE( ( r.time - asked ).count(), fc::seconds( GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC - 1 ).count() );
        BOOST_CHECK_LE( ( r.time - asked ).count(), fc::seconds( GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC + 3 ).count() );
      }
    }
    BOOST_CHECK_EQUAL( unable_to_check, requests - 1 );
    for( uint32_t i = 0; i < requests; ++i )
      BOOST_CHECK( !record_of( p2p(), target_at( 2 + i ) ) );
    BOOST_CHECK_EQUAL( number_of_connections(), 1u );

    silent_listener second_target( peer_thread, "0.0.0.0" );
    std::vector< std::unique_ptr< test_peer > > many;
    for( uint32_t i = 0; i < GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS + 2; ++i )
    {
      many.push_back( make_peer( "one of many peers asking" ) );
      connect_active( *many.back() );
    }
    for( uint32_t i = 0; i < many.size(); ++i )
      many[ i ]->send( check_of( fc::ip::endpoint( fc::ip::address( uint32_t( 0x7f000002 + i ) ), second_target.port() ), made_up_node_id( 1000 + i ) ) );
    for( const std::unique_ptr< test_peer >& peer : many )
      BOOST_REQUIRE( peer->wait_for( check_firewall_reply_message_type, reply_timeout ) );
    BOOST_CHECK_EQUAL( second_target.accepted(), size_t( GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS ) );
    require_kept( *asking );
  } );
}

/// Category 2 (firewall check): the node has no endpoint checked that it would not take from the peer asking. A test
/// dial to one is answered unable_to_check and not made; a peer asking to be checked at one (port 0, as it doesn't
/// listen) is answered unable_to_check, and no other peer is asked to check it
BOOST_AUTO_TEST_CASE( firewall_check_endpoints_refused_test )
{
  start_node();
  run( [&]()
  {
    silent_listener target( peer_thread, "0.0.0.0" );
    // the first peer to accept the node's hello is asked to check the node itself, and leaves that unanswered
    auto asking = make_peer( "peer asking for checks of endpoints it may not give" );
    connect_active( *asking );
    for( const fc::ip::endpoint& endpoint : { fc::ip::endpoint( fc::ip::address( "127.0.0.1" ), 0 ),
                                              fc::ip::endpoint( fc::ip::address( "0.0.0.0" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "::ffff:0.0.0.0" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "0.1.2.3" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "224.0.0.1" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "100.64.0.1" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "240.0.0.1" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "10.0.0.5" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "::7f00:1" ), target.port() ),
                                              fc::ip::endpoint( fc::ip::address( "64:ff9b::7f00:1" ), target.port() ) } )
    {
      BOOST_TEST_CONTEXT( std::string( endpoint ) )
      {
        const check_firewall_reply_message reply = request< check_firewall_reply_message >( *asking, check_of( endpoint, made_up_node_id( 1 ) ) );
        BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::unable_to_check ) );
      }
    }
    BOOST_CHECK_EQUAL( target.accepted(), 0u );

    auto checker = make_peer( "checking peer" );
    checker->on( check_firewall_message_type, []( test_peer& self, const message& m )
    {
      const check_firewall_message check = m.as< check_firewall_message >();
      check_firewall_reply_message answer;
      answer.node_id = check.node_id;
      answer.endpoint_checked = check.endpoint_to_check;
      answer.result = firewall_check_result::connection_successful;
      self.send( answer );
    } );
    connect_active( *checker );
    auto unlistening = make_peer( "peer asking to be checked that doesn't listen" );
    connect_active( *unlistening );
    const check_firewall_reply_message reply = request< check_firewall_reply_message >( *unlistening, check_firewall_message() );
    BOOST_CHECK_EQUAL( static_cast< int >( reply.result.value ), static_cast< int >( firewall_check_result::unable_to_check ) );
    BOOST_CHECK_EQUAL( checker->count( check_firewall_message_type ), 0u );
    require_kept( *unlistening );
  } );
}

/// Category 2 (firewall check): the endpoint an answer to the node's own check names is only the word of the peer
/// answering. One at another port, or at an address one peer alone named, leaves the node announcing its connection's
/// local address in its hello, and the next peer to accept its hello is asked again; one at its listening port that
/// two peers named is announced
BOOST_AUTO_TEST_CASE( own_endpoint_from_firewall_check_answers_test )
{
  start_node();
  run( [&]()
  {
    const uint16_t port = node_endpoint().port();
    const auto answering = [&]( const std::string& name, const fc::ip::endpoint& answer )
    {
      auto peer = make_peer( name );
      peer->on( check_firewall_message_type, [answer]( test_peer& self, const message& m )
      {
        check_firewall_reply_message reply;
        reply.node_id = m.as< check_firewall_message >().node_id;
        reply.endpoint_checked = answer;
        reply.result = firewall_check_result::connection_successful;
        self.send( reply );
      } );
      connect_active( *peer );
      BOOST_REQUIRE_MESSAGE( peer->wait_for( check_firewall_message_type, reply_timeout ), "the node did not ask " << name );
      return peer;
    };
    // what the node's hello to a new peer says it listens at; the peer doesn't accept that hello, so it isn't asked
    const auto announced = [&]()
    {
      auto probe = make_peer( "probe" );
      probe->ignore( hello_message_type );
      probe->connect( node_endpoint() );
      BOOST_REQUIRE( probe->wait_for( hello_message_type, reply_timeout ) );
      const hello_message hello = *probe->node_hello();
      return fc::ip::endpoint( hello.inbound_address, hello.inbound_port );
    };
    const fc::ip::endpoint local( fc::ip::address( "127.0.0.1" ), port );
    const fc::ip::endpoint named( fc::ip::address( "203.0.113.5" ), port );

    auto other_port = answering( "peer naming another port", fc::ip::endpoint( named.get_address(), port + 1 ) );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_CHECK( announced() == local );
    auto mapped = answering( "peer naming a mapped form", fc::ip::endpoint( fc::ip::address( "::ffff:203.0.113.5" ), port ) );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_CHECK( announced() == local );
    auto first = answering( "first peer naming the endpoint", named );
    fc::usleep( fc::seconds( 1 ) );
    BOOST_CHECK( announced() == local );
    BOOST_CHECK( p2p().get_info()[ "firewalled" ].as< firewalled_state >() == firewalled_state::unknown );

    auto second = answering( "second peer naming the endpoint", named );
    BOOST_REQUIRE( wait_until( [&]() { return p2p().get_info()[ "firewalled" ].as< firewalled_state >() == firewalled_state::not_firewalled; },
                               reply_timeout ) );
    BOOST_CHECK( announced() == named );
  } );
}

// ---------------------------------------------------------------------------------------------------------
// E. Node as a client during sync
// ---------------------------------------------------------------------------------------------------------

/// E1, E10: a peer that is ahead is synced from: ids requested, blocks fetched in batches no larger than
/// maximum_blocks_per_peer_during_syncing and applied in order, until the node is in sync; the peer delivers
/// each batch in reverse order
BOOST_AUTO_TEST_CASE( sync_test )
{
  const uint32_t count = 30;
  const uint32_t batch = 7;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( R"("maximum_blocks_per_peer_during_syncing":)" + std::to_string( batch ) );
  run( [&]()
  {
    std::mutex applied_mutex;
    std::vector< uint32_t > applied;
    auto block_conn = db->add_post_apply_block_handler( [&]( const block_notification& note )
    {
      std::lock_guard< std::mutex > guard( applied_mutex );
      applied.push_back( note.block_num );
    }, get_chain_plugin(), 0 );
    BOOST_SCOPE_EXIT( &block_conn ) { hive::utilities::disconnect_signal( block_conn ); } BOOST_SCOPE_EXIT_END

    auto peer = make_peer( "source peer" );
    peer->serve_blocks( chain );
    peer->on( fetch_items_message_type, []( test_peer& self, const message& m )
    {
      fetch_items_message request = m.as< fetch_items_message >();
      std::reverse( request.items_to_fetch.begin(), request.items_to_fetch.end() );
      self.answer( message( request ) );
    } );
    peer->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_block_num() == count; }, fc::seconds( 60 ) ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    {
      std::lock_guard< std::mutex > guard( applied_mutex );
      BOOST_REQUIRE_EQUAL( applied.size(), count );
      for( uint32_t i = 0; i < count; ++i )
        BOOST_CHECK_EQUAL( applied[ i ], i + 1 );
    }
    for( const fetch_items_message& request : peer->received_as< fetch_items_message >() )
    {
      BOOST_CHECK_EQUAL( request.item_type, static_cast< uint32_t >( block_message_type ) );
      BOOST_CHECK_LE( request.items_to_fetch.size(), batch );
    }
    // once it has everything, the node asks for more ids and is told there are none
    BOOST_CHECK( wait_until( [&]() { return peer->in_sync(); }, reply_timeout ) );
    require_kept( *peer );
  } );
}

/// A peer the node is fetching a transaction from when sync with it restarts (here it sends a synopsis ending in a block
/// the node lacks) is busy when the node learns the ids of its blocks, so it is not asked for them then. It is asked as
/// soon as it delivers the transaction, although nothing else happens that would make the node ask. The node is forced
/// to live sync so that it fetches transactions without producing blocks
BOOST_AUTO_TEST_CASE( sync_peer_busy_with_a_transaction_asked_for_blocks_once_it_delivers_test )
{
  const uint32_t count = 10;
  const uint32_t synced = 5;
  const fc::microseconds hold = fc::seconds( 3 );
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( "", false, { config_line_t( { "force-live-sync", { "true" } } ) } );
  run( [&]()
  {
    sync_node( chain, synced );
    const item_hash_t first_unsynced = chain[ synced ]->get_block_id();

    std::mutex delivered_mutex;
    fc::time_point transaction_delivered;
    auto peer = make_peer( "peer delivering a transaction late" );
    peer->on( fetch_items_message_type, [&]( test_peer& self, const message& m )
    {
      if( m.as< fetch_items_message >().item_type != trx_message_type )
      {
        self.answer( m );
        return;
      }
      self.later( hold, [&self, &delivered_mutex, &transaction_delivered, m]()
      {
        {
          std::lock_guard< std::mutex > guard( delivered_mutex );
          transaction_delivered = fc::time_point::now();
        }
        self.answer( m );
      } );
    } );
    const auto delivery_time = [&]()
    {
      std::lock_guard< std::mutex > guard( delivered_mutex );
      return transaction_delivered;
    };
    connect_active( *peer );
    BOOST_REQUIRE( wait_until( [&]() { return peer->in_sync(); }, reply_timeout ) );

    const full_transaction_ptr transaction = build_transfer( HIVE_INIT_MINER_NAME, HIVE_NULL_ACCOUNT, ASSET( "0.001 TESTS" ), "held",
                                                            get_default_expiration() );
    const item_hash_t transaction_hash = transaction->get_legacy_transaction_message_hash();
    peer->provide( { transaction } );
    peer->advertise( { transaction_hash } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *peer, transaction_hash ) != 0; }, reply_timeout ) );

    const size_t id_requests = peer->count( fetch_blockchain_item_ids_message_type );
    peer->serve_blocks( chain );
    peer->send( fetch_blockchain_item_ids_message( block_message_type, { chain.back()->get_block_id() } ) );
    BOOST_REQUIRE( wait_until( [&]() { return peer->count( fetch_blockchain_item_ids_message_type ) > id_requests; }, reply_timeout ) );
    BOOST_REQUIRE_MESSAGE( delivery_time() == fc::time_point(), "the transaction was delivered before sync restarted" );

    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return times_requested( *peer, first_unsynced ) != 0; }, hold + reply_timeout ),
                           "the peer was not asked for sync blocks after it delivered the transaction" );
    const fc::time_point delivered = delivery_time();
    BOOST_REQUIRE( delivered != fc::time_point() );
    const fc::time_point asked = first_request_time( *peer, first_unsynced );
    BOOST_CHECK( asked >= delivered );
    BOOST_CHECK_MESSAGE( asked - delivered < fc::seconds( 1 ),
                         "the peer was asked for sync blocks " << ( asked - delivered ).count() / 1000 << " ms after it delivered the transaction" );
    BOOST_REQUIRE_MESSAGE( head_reaches( count ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    require_kept( *peer );
  } );
}

/// A relay the node always has a transaction request outstanding with (it delivers each transaction a while after it
/// is asked, and advertises the next one before that) is never idle, yet the node asks it for the sync blocks it
/// offers once it has waited GRAPHENE_NET_SYNC_WAIT_FOR_TRANSACTIONS_SEC (6 s) with only transactions outstanding, and
/// syncs them. The node is forced to live sync so that it fetches transactions without producing blocks
BOOST_AUTO_TEST_CASE( sync_peer_always_fetching_a_transaction_asked_for_blocks_test )
{
  const uint32_t count = 10;
  const uint32_t synced = 5;
  const fc::microseconds hold = fc::seconds( 2 );
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( "", false, { config_line_t( { "force-live-sync", { "true" } } ) } );
  run( [&]()
  {
    sync_node( chain, synced );
    const item_hash_t first_unsynced = chain[ synced ]->get_block_id();

    std::mutex delivered_mutex;
    std::vector< std::pair< fc::time_point, fc::time_point > > transaction_requests; // when asked, when delivered
    auto peer = make_peer( "relay always fetching a transaction" );
    peer->on( fetch_items_message_type, [&]( test_peer& self, const message& m )
    {
      if( m.as< fetch_items_message >().item_type != trx_message_type )
      {
        self.answer( m );
        return;
      }
      size_t index = 0;
      {
        std::lock_guard< std::mutex > guard( delivered_mutex );
        index = transaction_requests.size();
        transaction_requests.emplace_back( fc::time_point::now(), fc::time_point() );
      }
      self.later( hold, [&self, &delivered_mutex, &transaction_requests, index, m]()
      {
        {
          std::lock_guard< std::mutex > guard( delivered_mutex );
          transaction_requests[ index ].second = fc::time_point::now();
        }
        self.answer( m );
      } );
    } );
    connect_active( *peer );
    BOOST_REQUIRE( wait_until( [&]() { return peer->in_sync(); }, reply_timeout ) );

    const std::vector< full_transaction_ptr > transactions = transfers( "always outstanding", 60 );
    const std::vector< item_hash_t > hashes = hashes_of( transactions );
    peer->provide( transactions );
    size_t advertised = 0;
    peer->advertise( { hashes[ advertised++ ] } );
    BOOST_REQUIRE( wait_until( [&]() { return times_requested( *peer, hashes.front() ) != 0; }, reply_timeout ) );

    peer->serve_blocks( chain );
    peer->send( fetch_blockchain_item_ids_message( block_message_type, { chain.back()->get_block_id() } ) );
    const fc::time_point deadline = fc::time_point::now() + fc::seconds( GRAPHENE_NET_SYNC_WAIT_FOR_TRANSACTIONS_SEC ) + reply_timeout;
    while( times_requested( *peer, first_unsynced ) == 0 && fc::time_point::now() < deadline && advertised < hashes.size() )
    {
      peer->advertise( { hashes[ advertised++ ] } );
      wait_until( [&]() { return times_requested( *peer, first_unsynced ) != 0; }, fc::microseconds( hold.count() / 2 ) );
    }
    BOOST_REQUIRE_MESSAGE( times_requested( *peer, first_unsynced ) != 0, "the peer was not asked for sync blocks" );
    const fc::time_point asked = first_request_time( *peer, first_unsynced );
    fc::usleep( hold + fc::seconds( 1 ) );
    {
      std::lock_guard< std::mutex > guard( delivered_mutex );
      BOOST_CHECK_MESSAGE( std::any_of( transaction_requests.begin(), transaction_requests.end(), [&]( const auto& request )
      {
        return request.first < asked && request.second > asked;
      } ), "no transaction request was outstanding when the peer was asked for sync blocks" );
    }
    BOOST_REQUIRE_MESSAGE( head_reaches( count ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    require_kept( *peer );
  } );
}

/// E2, E3, E6: invalid replies to the node's request for block ids end the connection: a list that is not
/// sequential, one that doesn't start at block 1 for an empty synopsis, and one implying more blocks than
/// could exist by now
BOOST_AUTO_TEST_CASE( invalid_sync_ids_test )
{
  const std::vector< block_ptr > chain = generate_chain( 7 );
  start_node();
  run( [&]()
  {
    const auto peer_answering = [&]( const std::string& name, uint32_t remaining, const std::vector< item_hash_t >& ids )
    {
      auto peer = make_peer( name );
      peer->serve_blocks( chain );
      peer->on( fetch_blockchain_item_ids_message_type, [remaining, ids]( test_peer& self, const message& )
      {
        self.send( blockchain_item_ids_inventory_message( remaining, block_message_type, ids ) );
      } );
      peer->connect( node_endpoint() );
      return peer;
    };
    const auto id = [&]( uint32_t num ) { return item_hash_t( chain[ num - 1 ]->get_block_id() ); };

    auto unordered = peer_answering( "unordered ids", 0, { id( 1 ), id( 3 ), id( 2 ) } );
    require_closed_with( *unordered, "invalid response" );

    auto late_start = peer_answering( "ids not from block 1", 0, { id( 2 ), id( 3 ) } );
    require_closed_with( *late_start, "invalid response" );
    BOOST_CHECK_EQUAL( get_block_num(), 0u );

    // the plausibility check counts from the newest block both have, so give the node some first
    auto source = make_peer( "source of the first blocks" );
    source->serve_blocks( std::vector< block_ptr >( chain.begin(), chain.begin() + 5 ) );
    source->connect( node_endpoint() );
    BOOST_REQUIRE( wait_until( [&]() { return get_block_num() == 5; }, fc::seconds( 30 ) ) );

    // a million more blocks would reach about a month past now
    auto too_many = peer_answering( "implausibly many ids", 1000000, { id( 5 ), id( 6 ), id( 7 ) } );
    require_closed_with( *too_many, "more sync blocks than could possibly exist" );
  } );
}

/// E6 at genesis: a node without blocks measures the plausible number of sync blocks from the genesis time,
/// so a count reaching far past now ends the connection
BOOST_AUTO_TEST_CASE( implausible_sync_count_at_genesis_test )
{
  const std::vector< block_ptr > chain = generate_chain( 2 );
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "boasting peer" );
    peer->serve_blocks( chain );
    peer->on( fetch_blockchain_item_ids_message_type, [&]( test_peer& self, const message& m )
    {
      // genesis is 20 minutes ago, so a million more blocks would reach about a month past now
      self.send( blockchain_item_ids_inventory_message( 1000000, block_message_type,
                                                        { chain[ 0 ]->get_block_id(), chain[ 1 ]->get_block_id() } ) );
    } );
    peer->connect( node_endpoint() );
    require_closed_with( *peer, "more sync blocks than could possibly exist" );
    BOOST_CHECK_EQUAL( peer->count( fetch_blockchain_item_ids_message_type ), 1u );
    BOOST_CHECK_EQUAL( get_block_num(), 0u );
  } );
}

/// E4: a reply that doesn't start at one of the synopsis ids ends the connection
BOOST_AUTO_TEST_CASE( sync_ids_off_synopsis_test )
{
  const std::vector< block_ptr > chain = generate_chain( 10 );
  start_node();
  run( [&]()
  {
    // the node first syncs the first five blocks, so its later synopsis is not empty
    auto first = make_peer( "first source" );
    first->serve_blocks( std::vector< block_ptr >( chain.begin(), chain.begin() + 5 ) );
    first->connect( node_endpoint() );
    BOOST_REQUIRE( wait_until( [&]() { return get_block_num() == 5; }, fc::seconds( 30 ) ) );

    auto peer = make_peer( "off synopsis" );
    peer->serve_blocks( chain );
    peer->on( fetch_blockchain_item_ids_message_type, [&]( test_peer& self, const message& )
    {
      self.send( blockchain_item_ids_inventory_message( 0, block_message_type, { chain[ 7 ]->get_block_id(), chain[ 8 ]->get_block_id() } ) );
    } );
    peer->connect( node_endpoint() );
    require_closed_with( *peer, "invalid response" );
  } );
}

/// E5: block ids the node didn't ask for are ignored
BOOST_AUTO_TEST_CASE( unrequested_sync_ids_test )
{
  const std::vector< block_ptr > chain = generate_chain( 5 );
  start_node();
  run( [&]()
  {
    auto peer = make_peer( "chatty peer" );
    connect_active( *peer );
    // the node's own request has been answered (we have nothing it lacks); this one it didn't ask for
    peer->send( blockchain_item_ids_inventory_message( 0, block_message_type, { chain[ 0 ]->get_block_id(), chain[ 1 ]->get_block_id() } ) );
    require_kept( *peer );
    BOOST_CHECK_EQUAL( peer->count( fetch_items_message_type ), 0u );
    BOOST_CHECK_EQUAL( get_block_num(), 0u );
  } );
}

/// A request for block ids or a reply to ours whose item type is not the block type ends the connection at the first
/// such message, unanswered, while the chain's writer is held inside the application of a block with the write lock
/// taken: the node doesn't wait for the chain to judge it
BOOST_AUTO_TEST_CASE( sync_messages_of_other_item_types_test )
{
  const uint32_t count = 10;
  const uint32_t stall_at = 6;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node();
  run( [&]()
  {
    sync_node( chain, stall_at - 1 );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    const item_hash_t head = head_block_id();
    chain_stall stall( *db, get_chain_plugin(), stall_at );
    auto source = make_peer( "source" );
    source->serve_blocks( chain );
    connect_active( *source );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return stall.holding(); }, reply_timeout ), "the chain did not stall" );

    auto asking = make_peer( "asking for transaction ids" );
    connect_active( *asking );
    BOOST_REQUIRE( wait_until( [&]() { return asking->in_sync(); }, reply_timeout ) );
    const size_t replies_before = asking->count( blockchain_item_ids_inventory_message_type );
    asking->send( fetch_blockchain_item_ids_message( trx_message_type, { head } ) );
    require_closed_with( *asking, "only blocks are synced" );
    BOOST_CHECK_EQUAL( asking->count( blockchain_item_ids_inventory_message_type ), replies_before );

    auto answering = make_peer( "answering with transaction ids" );
    answering->on( fetch_blockchain_item_ids_message_type, []( test_peer& self, const message& m )
    {
      const fetch_blockchain_item_ids_message request = m.as< fetch_blockchain_item_ids_message >();
      self.send( blockchain_item_ids_inventory_message( 0, trx_message_type, { request.blockchain_synopsis.back() } ) );
    } );
    answering->connect( node_endpoint() );
    require_closed_with( *answering, "only blocks are synced" );
    BOOST_CHECK_EQUAL( answering->count( fetch_blockchain_item_ids_message_type ), 1u );
    BOOST_CHECK( stall.holding() );
  } );
}

/// A synopsis of more than GRAPHENE_NET_MAX_BLOCKCHAIN_SYNOPSIS_IDS ids, or a reply to the node's request for block ids
/// of more than GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY ids, ends the connection unanswered. Ones at the limits are
/// handled, and so is the longest synopsis an honest node sends (34 ids, for any 32-bit block number).
BOOST_AUTO_TEST_CASE( sync_message_size_limits_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t blocks = 20;
    schedule_blocks( blocks );
    BOOST_REQUIRE_EQUAL( get_block_num(), blocks );
    const item_hash_t head = block_id( blocks );

    // ids the node doesn't know, then its head, so that it answers with just the head
    const auto synopsis_of = [&]( size_t size )
    {
      std::vector< item_hash_t > synopsis;
      for( size_t i = 1; i < size; ++i )
        synopsis.push_back( fake_block_id( static_cast< uint32_t >( i ), "unknown synopsis block" ) );
      synopsis.push_back( head );
      return synopsis;
    };
    for( const size_t size : { size_t( 34 ), size_t( GRAPHENE_NET_MAX_BLOCKCHAIN_SYNOPSIS_IDS ) } )
    {
      auto peer = make_peer( "synopsis of " + std::to_string( size ) + " ids" );
      connect_active( *peer );
      const blockchain_item_ids_inventory_message reply =
        request< blockchain_item_ids_inventory_message >( *peer, fetch_blockchain_item_ids_message( block_message_type, synopsis_of( size ) ) );
      BOOST_REQUIRE_EQUAL( reply.item_hashes_available.size(), 1u );
      BOOST_CHECK( reply.item_hashes_available.front() == head );
      require_kept( *peer );
    }
    auto long_synopsis = make_peer( "synopsis over the limit" );
    connect_active( *long_synopsis );
    const size_t replies_before = long_synopsis->count( blockchain_item_ids_inventory_message_type );
    long_synopsis->send( fetch_blockchain_item_ids_message( block_message_type, synopsis_of( GRAPHENE_NET_MAX_BLOCKCHAIN_SYNOPSIS_IDS + 1 ) ) );
    require_closed_with( *long_synopsis, "more than the" );
    BOOST_CHECK_EQUAL( long_synopsis->count( blockchain_item_ids_inventory_message_type ), replies_before );

    // the node's head, then ids of blocks after it; the node's later requests are left unanswered
    const auto answering_with = [&]( size_t size )
    {
      auto peer = make_peer( "reply of " + std::to_string( size ) + " ids" );
      auto answered = std::make_shared< std::atomic< bool > >( false );
      peer->on( fetch_blockchain_item_ids_message_type, [&, size, answered]( test_peer& self, const message& )
      {
        if( answered->exchange( true ) )
          return;
        std::vector< item_hash_t > ids{ head };
        for( uint32_t num = blocks + 1; ids.size() < size; ++num )
          ids.push_back( fake_block_id( num, "offered block" ) );
        self.send( blockchain_item_ids_inventory_message( 0, block_message_type, ids ) );
      } );
      peer->connect( node_endpoint() );
      return peer;
    };
    auto at_limit = answering_with( GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY );
    BOOST_REQUIRE( at_limit->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
    require_kept( *at_limit );
    auto over_limit = answering_with( GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY + 1 );
    require_closed_with( *over_limit, "more than the" );
    BOOST_CHECK_EQUAL( over_limit->count( fetch_items_message_type ), 0u );
  } );
}

/// A synopsis of more than GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS ids is answered at most
/// GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES times within GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC; later
/// ones are left unanswered and demote their sender as a block source, while its shorter synopses are still answered,
/// and one past GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES ends the connection.  A peer asking just as often with the
/// longest synopsis an honest node sends (34 ids) is answered every time and kept.
BOOST_AUTO_TEST_CASE( long_synopses_rate_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t blocks = 20;
    schedule_blocks( blocks );
    BOOST_REQUIRE_EQUAL( get_block_num(), blocks );
    const item_hash_t head = block_id( blocks );

    // ids the node doesn't know, then its head, so that it answers with just the head
    const auto synopsis_of = [&]( size_t size )
    {
      std::vector< item_hash_t > synopsis;
      for( size_t i = 1; i < size; ++i )
        synopsis.push_back( fake_block_id( static_cast< uint32_t >( i ), "unknown synopsis block" ) );
      synopsis.push_back( head );
      return fetch_blockchain_item_ids_message( block_message_type, synopsis );
    };
    const auto ask = [&]( test_peer& peer, size_t size )
    {
      const blockchain_item_ids_inventory_message reply = request< blockchain_item_ids_inventory_message >( peer, synopsis_of( size ) );
      BOOST_REQUIRE_EQUAL( reply.item_hashes_available.size(), 1u );
      BOOST_CHECK( reply.item_hashes_available.front() == head );
    };
    const size_t long_synopsis = GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS + 1;

    auto honest = make_peer( "longest honest synopses" );
    connect_active( *honest );
    for( uint32_t i = 0; i <= GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES; ++i )
      ask( *honest, 34 );
    require_kept( *honest );
    BOOST_CHECK_EQUAL( honest->count( blockchain_item_ids_inventory_message_type ), size_t( GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES + 1 ) );
    BOOST_CHECK( !peer_info( *honest )[ "block_fetching_deprioritized" ].as_bool() );

    auto streaming = make_peer( "long synopses" );
    connect_active( *streaming );
    for( uint32_t i = 0; i < GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES; ++i )
      ask( *streaming, long_synopsis );
    BOOST_CHECK( !peer_info( *streaming )[ "block_fetching_deprioritized" ].as_bool() );
    // each long synopsis from now on is followed by a short one, which is answered
    for( uint32_t i = GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES; i < GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES; ++i )
    {
      streaming->send( synopsis_of( long_synopsis ) );
      ask( *streaming, 2 );
    }
    require_kept( *streaming );
    BOOST_CHECK_EQUAL( streaming->count( blockchain_item_ids_inventory_message_type ), size_t( GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES ) );
    BOOST_CHECK( peer_info( *streaming )[ "block_fetching_deprioritized" ].as_bool() );

    streaming->send( synopsis_of( long_synopsis ) );
    require_closed_with( *streaming, "blockchain synopses of more than" );
    BOOST_CHECK_EQUAL( streaming->count( blockchain_item_ids_inventory_message_type ), size_t( GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES ) );
    require_kept( *honest );
  } );
}

/// A reply of just a block the node has, once the ids the peer offered before were all dropped (they don't follow on
/// from it: the peer switched forks), leaves the node with no ids to fetch from the peer; it asks the peer again and
/// keeps it
BOOST_AUTO_TEST_CASE( sync_ids_reply_of_one_known_block_test )
{
  start_node();
  run( [&]()
  {
    const uint32_t blocks = 20;
    schedule_blocks( blocks );
    BOOST_REQUIRE_EQUAL( get_block_num(), blocks );
    const item_hash_t head = block_id( blocks );
    const item_hash_t last_offered = fake_block_id( blocks + 5, "abandoned fork" );

    std::atomic< int > replies = 0;
    auto peer = make_peer( "peer that switched forks" );
    peer->on( fetch_blockchain_item_ids_message_type, [&]( test_peer& self, const message& )
    {
      if( replies++ == 0 )
      {
        // the node's head, then blocks it doesn't have, with more to come
        std::vector< item_hash_t > ids{ head };
        for( uint32_t num = blocks + 1; num <= blocks + 5; ++num )
          ids.push_back( fake_block_id( num, "abandoned fork" ) );
        self.send( blockchain_item_ids_inventory_message( 10, block_message_type, ids ) );
      }
      else
        self.send( blockchain_item_ids_inventory_message( 0, block_message_type, { head } ) );
    } );
    peer->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( peer->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout, 3 ), "the node did not ask a third time" );
    const std::vector< fetch_blockchain_item_ids_message > requests = peer->received_as< fetch_blockchain_item_ids_message >();
    // the second request still built on the offered ids, the third one no more
    BOOST_CHECK( requests[ 1 ].blockchain_synopsis.back() == last_offered );
    BOOST_CHECK( requests[ 2 ].blockchain_synopsis.back() == head );
    BOOST_CHECK( !peer->closed() );
    BOOST_CHECK_EQUAL( get_block_num(), blocks );
  } );
}

/// E7 (T): a request for block ids that is ignored ends the connection once active_ignored_request_timeout
/// (2 s here) passes
BOOST_AUTO_TEST_CASE( ignored_sync_ids_request_test )
{
  const fc::microseconds timeout = fc::seconds( 2 );
  const std::vector< block_ptr > chain = generate_chain( 5 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ) );
  run( [&]()
  {
    auto peer = make_peer( "silent source" );
    peer->serve_blocks( chain );
    peer->ignore( fetch_blockchain_item_ids_message_type );
    peer->connect( node_endpoint() );
    BOOST_REQUIRE( peer->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
    const fc::time_point requested = peer->received( fetch_blockchain_item_ids_message_type ).front().time;
    BOOST_REQUIRE( peer->wait_closed( timeout + fc::seconds( 1 + 10 ) ) );
    BOOST_CHECK_GE( ( peer->closed_at() - requested ).count(), timeout.count() - fc::milliseconds( 100 ).count() );
  } );
}

/// E8 (T): sync blocks that are not delivered end the connection once active_ignored_request_timeout (2 s here)
/// passes; blocks delivered slowly, well inside it, don't
BOOST_AUTO_TEST_CASE( undelivered_sync_blocks_test )
{
  const fc::microseconds timeout = fc::seconds( 2 );
  const std::vector< block_ptr > chain = generate_chain( 6 );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ) +
              R"(,"maximum_blocks_per_peer_during_syncing":2)" );
  run( [&]()
  {
    auto withholding = make_peer( "withholding source" );
    withholding->serve_blocks( chain );
    withholding->ignore( fetch_items_message_type );
    withholding->connect( node_endpoint() );
    BOOST_REQUIRE( withholding->wait_for( fetch_items_message_type, reply_timeout ) );
    const fc::time_point requested = withholding->received( fetch_items_message_type ).front().time;
    BOOST_REQUIRE( withholding->wait_closed( timeout + fc::seconds( 1 + 10 ) ) );
    BOOST_CHECK_GE( ( withholding->closed_at() - requested ).count(), timeout.count() - fc::milliseconds( 100 ).count() );

    auto slow = make_peer( "slow source" );
    slow->serve_blocks( chain );
    slow->answer_after( fetch_items_message_type, fc::microseconds( timeout.count() / 3 ) );
    slow->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_block_num() == chain.size(); }, fc::seconds( 60 ) ), "head is " << get_block_num() );
    BOOST_CHECK( !slow->closed() );
  } );
}

/// E9: item_not_available for the sync blocks a peer offered ends the connection when the peer needs nothing
/// from the node; while the node thinks the peer needs its blocks, it only stops fetching from it and keeps it
BOOST_AUTO_TEST_CASE( missing_sync_item_test )
{
  const std::vector< block_ptr > chain = generate_chain( 5 );
  start_node();
  run( [&]()
  {
    const auto forgetful_peer = [&]( const std::string& name, bool tells_head )
    {
      auto peer = make_peer( name );
      peer->serve_blocks( chain );
      peer->on( fetch_items_message_type, []( test_peer& self, const message& m )
      {
        const fetch_items_message request = m.as< fetch_items_message >();
        for( const item_hash_t& hash : request.items_to_fetch )
          self.send( item_not_available_message( item_id( request.item_type, hash ) ) );
      } );
      if( tells_head )
        peer->on( fetch_blockchain_item_ids_message_type, [&]( test_peer& self, const message& m )
        {
          // asking for blocks after our head first tells the node we need none of its blocks
          self.send( fetch_blockchain_item_ids_message( block_message_type, { chain.back()->get_block_id() } ) );
          self.answer( m );
        } );
      peer->connect( node_endpoint() );
      return peer;
    };

    auto in_need = forgetful_peer( "forgetful peer the node may serve", false );
    BOOST_REQUIRE( in_need->wait_for( fetch_items_message_type, reply_timeout ) );
    require_kept( *in_need );
    const size_t requests = in_need->count( fetch_items_message_type );
    fc::usleep( quiet_period );
    BOOST_CHECK_EQUAL( in_need->count( fetch_items_message_type ), requests );
    in_need->close();

    auto satisfied = forgetful_peer( "forgetful peer in need of nothing", true );
    require_closed_with( *satisfied, "missing a sync item you claim to have" );
    BOOST_CHECK_EQUAL( get_block_num(), 0u );
  } );
}

/// E11: a sync block with an invalid signature ends the connection and is not applied
BOOST_AUTO_TEST_CASE( invalid_sync_block_test )
{
  const std::vector< block_ptr > chain = generate_chain( 5 );
  start_node();
  run( [&]()
  {
    std::vector< block_ptr > bad_chain = chain;
    bad_chain[ 2 ] = with_bad_signature( chain[ 2 ] );
    auto peer = make_peer( "forging source" );
    peer->serve_blocks( bad_chain );
    peer->connect( node_endpoint() );
    BOOST_REQUIRE( peer->wait_closed( fc::seconds( 30 ) ) );
    BOOST_CHECK( peer->closing_message() );
    BOOST_CHECK_LT( get_block_num(), 3u );

    // a good source completes the sync
    auto good = make_peer( "good source" );
    good->serve_blocks( chain );
    good->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_block_num() == chain.size(); }, fc::seconds( 60 ) ), "head is " << get_block_num() );
  } );
}

/// E12: a peer whose chain forked from the node's below the node's last irreversible block shares no block of
/// the synopsis the node sends (it starts there), so it has nothing for the node: none of its blocks is fetched,
/// the node keeps its own chain and the connection. Asked by that peer for the blocks after one of its fork, the
/// node offers none, again without a disconnect. The rest of the catalogue item is not reachable: handle_block()
/// never reports block_older_than_undo_history (a TODO in p2p_plugin), so fetching from such a peer is never
/// inhibited, and "you are on a fork I'm unable to switch to" needs the node to take a reference point on the
/// other fork, which it takes only from blocks it accepted and ids it has.
BOOST_AUTO_TEST_CASE( fork_below_last_irreversible_test )
{
  // early in the chain a block becomes irreversible HIVE_MAX_WITNESSES blocks after it
  const uint32_t length = HIVE_MAX_WITNESSES + 5;
  const std::vector< block_ptr > fork = generate_chain( length + 8, 3 );
  const std::vector< block_ptr > chain = generate_chain( length );
  BOOST_REQUIRE( fork[ 1 ]->get_block_id() == chain[ 1 ]->get_block_id() );
  BOOST_REQUIRE( fork[ 2 ]->get_block_id() != chain[ 2 ]->get_block_id() );
  start_node();
  run( [&]()
  {
    sync_node( chain, length );
    BOOST_REQUIRE_GE( last_irreversible_block_num(), 3u );

    auto forked = make_peer( "peer on an old fork" );
    forked->serve_blocks( fork );
    forked->connect( node_endpoint() );
    BOOST_REQUIRE( forked->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
    BOOST_REQUIRE( wait_until( [&]() { return forked->in_sync(); }, reply_timeout ) );
    const blockchain_item_ids_inventory_message reply =
      request< blockchain_item_ids_inventory_message >( *forked, fetch_blockchain_item_ids_message( block_message_type, { fork[ length + 4 ]->get_block_id() } ) );
    BOOST_CHECK( reply.item_hashes_available.empty() );
    require_kept( *forked );
    BOOST_CHECK_EQUAL( forked->count( fetch_items_message_type ), 0u );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
  } );
}

/// E13: a peer that disconnects in the middle of sync doesn't stall the node: it syncs the rest when a
/// source comes back
BOOST_AUTO_TEST_CASE( sync_source_leaves_test )
{
  const uint32_t count = 20;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( R"("maximum_blocks_per_peer_during_syncing":5)" );
  run( [&]()
  {
    auto leaving = make_peer( "leaving source" );
    leaving->serve_blocks( chain );
    leaving->on( fetch_items_message_type, []( test_peer& self, const message& m )
    {
      // delivers the first batch and leaves
      if( self.count( fetch_items_message_type ) != 1 )
        return;
      self.answer( m );
      self.later( fc::milliseconds( 50 ), [&self]() { self.close(); } );
    } );
    leaving->connect( node_endpoint() );
    BOOST_REQUIRE( leaving->wait_closed( reply_timeout ) );
    const uint32_t reached = get_block_num();
    BOOST_CHECK_LT( reached, count );

    auto returning = make_peer( "returning source" );
    returning->serve_blocks( chain );
    returning->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return get_block_num() == count; }, fc::seconds( 60 ) ), "head is " << get_block_num() );
  } );
}

/// Category 2 (sync from several peers): sync requests are spread over the peers that have the blocks, and when
/// one of them leaves in the middle of the sync the other completes it. Both deliver each batch 300 ms after the
/// request, so the second peer joins before the first could deliver everything.
BOOST_AUTO_TEST_CASE( sync_from_several_peers_test )
{
  const uint32_t count = 40;
  const std::vector< block_ptr > chain = generate_chain( count );
  start_node( R"("maximum_blocks_per_peer_during_syncing":5)" );
  run( [&]()
  {
    const fc::microseconds delay = fc::milliseconds( 300 );
    auto leaving = make_peer( "source leaving after two batches" );
    leaving->serve_blocks( chain );
    leaving->on( fetch_items_message_type, [delay]( test_peer& self, const message& m )
    {
      self.later( delay, [&self, m]()
      {
        self.answer( m );
        if( self.count( fetch_items_message_type ) >= 2 )
          self.later( fc::milliseconds( 50 ), [&self]() { self.close(); } );
      } );
    } );
    auto staying = make_peer( "staying source" );
    staying->serve_blocks( chain );
    staying->answer_after( fetch_items_message_type, delay );
    leaving->connect( node_endpoint() );
    staying->connect( node_endpoint() );

    BOOST_REQUIRE_MESSAGE( head_reaches( count, fc::seconds( 60 ) ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    BOOST_CHECK( leaving->closed() );
    BOOST_CHECK_GE( leaving->count( fetch_items_message_type ), 1u );
    BOOST_CHECK_GE( staying->count( fetch_items_message_type ), 1u );
    require_kept( *staying );
  } );
}

/// Category 2 (stalling peer): a sync source that stops delivering doesn't hold the sync up for longer than
/// active_ignored_request_timeout (2 s here): it is disconnected and an honest source delivers its blocks. In
/// live mode, a peer advertising a run of block ids it then withholds doesn't keep the node from fetching the
/// real next block from an honest peer.
BOOST_AUTO_TEST_CASE( stalling_peer_test )
{
  const fc::microseconds timeout = fc::seconds( 2 );
  const uint32_t count = 20;
  const std::vector< block_ptr > chain = generate_chain( count + 1 );
  const std::vector< block_ptr > sync_part( chain.begin(), chain.begin() + count );
  start_node( R"("active_ignored_request_timeout_microseconds":)" + std::to_string( timeout.count() ) +
              R"(,"maximum_blocks_per_peer_during_syncing":5)" );
  run( [&]()
  {
    auto staller = make_peer( "stalling source" );
    staller->serve_blocks( sync_part );
    staller->ignore( fetch_items_message_type );
    staller->connect( node_endpoint() );
    BOOST_REQUIRE( staller->wait_for( fetch_items_message_type, reply_timeout ) );
    auto honest = make_peer( "honest source" );
    honest->serve_blocks( sync_part );
    honest->connect( node_endpoint() );
    BOOST_REQUIRE_MESSAGE( head_reaches( count, timeout + fc::seconds( 1 + 10 + 10 ) ), "head is " << get_block_num() );
    BOOST_CHECK( staller->closed() );
    BOOST_REQUIRE( wait_until( [&]() { return honest->in_sync(); }, reply_timeout ) );

    honest->provide_blocks( chain );
    auto flooder = make_peer( "withholding advertiser" );
    connect_active( *flooder );
    std::vector< item_hash_t > fakes;
    for( uint32_t num = count + 1; num <= count + GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS; ++num )
      fakes.push_back( fake_block_id( num, "withheld block" ) );
    flooder->advertise( block_message_type, fakes );
    BOOST_REQUIRE( flooder->wait_for( fetch_items_message_type, reply_timeout ) );
    honest->advertise( block_message_type, { chain.back()->get_block_id() } );
    BOOST_REQUIRE_MESSAGE( head_reaches( count + 1 ), "head is " << get_block_num() );
    BOOST_CHECK( head_block_id() == chain.back()->get_block_id() );
    BOOST_CHECK( !honest->closed() );
  } );
}

// ---------------------------------------------------------------------------------------------------------
// F. Connection lifetime
// ---------------------------------------------------------------------------------------------------------

/// F1, F2 (T): a silent active peer gets a keepalive current_time_request after half of the inactivity
/// timeout (10 block intervals, 30 s); one that answers is kept, one that doesn't is disconnected for
/// inactivity at the full timeout and, as it keeps its socket open, forcibly closed GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT
/// (20 s) later. Both intervals are hard-coded, so the case takes about a minute.
BOOST_AUTO_TEST_CASE( inactivity_test )
{
  start_node();
  run( [&]()
  {
    const fc::microseconds inactivity_timeout = fc::seconds( 10 * HIVE_BLOCK_INTERVAL );
    const fc::microseconds keepalive_after = fc::seconds( 10 * HIVE_BLOCK_INTERVAL / 2 );
    // the node checks once a second and its timestamps are in whole seconds; the late slack is for a loaded host
    const fc::microseconds early = fc::seconds( 1 );
    const fc::microseconds late = fc::seconds( 1 + 10 );

    auto answering = make_peer( "answering peer" );
    connect_active( *answering );
    auto silent = make_peer( "silent peer" );
    silent->ignore( current_time_request_message_type );
    silent->keep_open_when_asked_to_close();
    connect_active( *silent );
    // when the node last heard from the silent peer
    const fc::time_point last_heard = fc::time_point::now();

    // the node asks for the time right after the handshake too; a keepalive comes later
    const auto first_keepalive = [&]()
    {
      fc::optional< fc::time_point > first;
      for( const received_message& r : silent->received( current_time_request_message_type ) )
        if( r.time > last_heard + early )
          return fc::optional< fc::time_point >( r.time );
      return first;
    };
    BOOST_REQUIRE( wait_until( [&]() { return bool( first_keepalive() ); }, keepalive_after + late ) );
    BOOST_CHECK_GE( ( *first_keepalive() - last_heard ).count(), ( keepalive_after - early ).count() );

    BOOST_REQUIRE( wait_until( [&]() { return bool( silent->closing_message() ); }, inactivity_timeout - keepalive_after + late ) );
    const fc::time_point asked_to_close = silent->received( closing_connection_message_type ).front().time;
    BOOST_CHECK_GE( ( asked_to_close - last_heard ).count(), ( inactivity_timeout - early ).count() );
    BOOST_CHECK( silent->closing_message()->reason_for_closing.find( "inactivity" ) != std::string::npos );
    BOOST_CHECK( !silent->closed() );

    BOOST_REQUIRE( silent->wait_closed( fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT ) + late ) );
    BOOST_CHECK_GE( ( silent->closed_at() - asked_to_close ).count(), ( fc::seconds( GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT ) - early ).count() );
    BOOST_CHECK( !silent->closed_by_us() );

    BOOST_CHECK( answering->count( current_time_request_message_type ) >= 1 );
    BOOST_CHECK( !answering->closed() );
    BOOST_CHECK( node_lists( *answering ) );
  } );
}

/// F3 (T): an outbound peer that rejected the node, or closed the connection during the handshake, is dialed
/// again only once the retry delay has passed: peer_connection_retry_timeout (2 s here) times the number of failed
/// attempts plus one, so 4 s after a rejection (which counts as a failed attempt) and 2 s after the closed
/// handshake. The connect loop runs at least every GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC (10 s), so the redial
/// comes by then, plus slack. The second dial is answered by a new peer listening on the same port.
BOOST_AUTO_TEST_CASE( outbound_retry_delay_test )
{
  const uint32_t retry = 2;
  start_node( R"("peer_connection_retry_timeout":)" + std::to_string( retry ) );
  run( [&]()
  {
    const auto redial_delay = [&]( std::unique_ptr< test_peer > first, const std::function< void( test_peer& ) >& fail )
    {
      const fc::ip::endpoint endpoint = first->listen();
      p2p().add_node( endpoint );
      BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return first->connected(); }, fc::seconds( 30 ) ), "the node did not dial the peer" );
      const fc::time_point dialed = first->connected_at();
      fail( *first );
      BOOST_REQUIRE( first->wait_closed( reply_timeout ) );
      first.reset();
      auto again = make_peer( "peer listening again" );
      again->listen( endpoint.port() );
      BOOST_REQUIRE_MESSAGE( again->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 2 * retry + GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC + 10 ) ),
                             "the node did not dial the peer again" );
      return again->connected_at() - dialed;
    };
    // the node records the attempt in whole seconds
    const fc::microseconds rounding = fc::seconds( 1 );

    auto rejecting = make_peer( "rejecting peer" );
    rejecting->on( hello_message_type, []( test_peer& self, const message& )
    {
      self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                              rejection_reason_code::not_accepting_connections, "rejected by the test" ) );
    } );
    const fc::microseconds after_rejection = redial_delay( std::move( rejecting ), []( test_peer& ) {} );
    BOOST_CHECK_GE( after_rejection.count(), ( fc::seconds( 2 * retry ) - rounding ).count() );

    auto closing = make_peer( "peer closing the handshake" );
    closing->hello().count = 0;
    closing->ignore( hello_message_type );
    closing->ignore( legacy_hello_message_type );
    const fc::microseconds after_closing = redial_delay( std::move( closing ), []( test_peer& peer ) { peer.close(); } );
    BOOST_CHECK_GE( after_closing.count(), ( fc::seconds( retry ) - rounding ).count() );
  } );
}

/// Has @p relay name @p candidate, listening at @p endpoint, to the node in an address message
static void name_candidate( test_peer& relay, const test_peer& candidate, const fc::ip::endpoint& endpoint )
{
  address_message addresses;
  addresses.addresses.emplace_back( endpoint, fc::time_point_sec( fc::time_point::now() ), fc::microseconds(), candidate.node_id(),
                                    peer_connection_direction::outbound, firewalled_state::not_firewalled );
  relay.send( addresses );
}

/// p2p-parameters that make the test peers on 127.0.0.1 peers like any other: loopback is not exempt from the per-host
/// limit, so no peer counts as one the operator configured, and the per-host limit is off
const std::string loopback_not_configured = R"("host_limit_exempt_subnets":[],"maximum_connections_per_host":0)";

/// F4 (T): while the node is behind (an idle node: its head is far older than a minute), its three peers deliver it no
/// block: they answer keepalives, and requests for block ids with nothing it lacks. Holding more than its two desired
/// connections, the node doesn't dial a candidate one of them names until peer_expansion_timeout (4 s here) passed with no
/// block delivered; then it dials it past the desired connections, and syncs the chain from it. Only then does it close
/// a peer it had, all of which delivered nothing: one, for the one dialed peer that delivered, although the desired two
/// would leave room for closing two. The candidate is kept, and the closed peer dialing the node again is taken back at
/// once
BOOST_AUTO_TEST_CASE( peer_expansion_finds_a_serving_peer_test )
{
  const uint32_t synced = 5;
  const uint32_t ahead = 10;
  const uint32_t expansion_timeout = 4;
  const std::vector< block_ptr > chain = generate_chain( synced + ahead );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2,)" +
              loopback_not_configured );
  run( [&]()
  {
    sync_node( chain, synced );
    // the source delivered its last block before this
    const fc::time_point synced_at = fc::time_point::now();
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > had;
    for( const char* name : { "first peer delivering nothing", "second peer delivering nothing", "third peer delivering nothing" } )
    {
      had.push_back( make_peer( name ) );
      connect_active( *had.back() );
    }
    auto candidate = make_peer( "serving candidate" );
    candidate->serve_blocks( chain );
    name_candidate( *had.front(), *candidate, candidate->listen() );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( expansion_timeout + 15 ) ),
                           "the node did not dial the candidate" );
    // the node checks once a second, and the source's last block came a little before synced_at
    BOOST_CHECK_GE( ( candidate->connected_at() - synced_at ).count(), fc::seconds( expansion_timeout - 2 ).count() );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + ahead ), "head is " << get_block_num() );

    const auto closed = [&]()
    {
      std::vector< test_peer* > result;
      for( const auto& peer : had )
        if( peer->closed() )
          result.push_back( peer.get() );
      return result;
    };
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return !closed().empty(); }, reply_timeout ), "the node closed none of the peers it had" );
    require_kept( *candidate );
    BOOST_REQUIRE_MESSAGE( closed().size() == 1, "the node closed " << closed().size() << " of the peers it had" );
    test_peer& closed_peer = *closed().front();
    require_closed_with( closed_peer, "nothing I could use" );
    BOOST_CHECK_GE( closed_peer.closed_at().time_since_epoch().count(), candidate->connected_at().time_since_epoch().count() );
    BOOST_CHECK_EQUAL( number_of_connections(), 3u );

    auto back = make_peer( "closed peer dialing again" );
    back->hello().node_id = closed_peer.node_id();
    back->hello().key = closed_peer.key();
    connect_active( *back );
    require_kept( *back );
  } );
}

/// F4a (T): as in F4 the node, behind with three peers that deliver it nothing over its two desired connections, dials a
/// candidate a peer names once peer_expansion_timeout (4 s here) passed; the candidate delivers nothing either. A peer
/// that dials the node meanwhile delivers it the chain: the node didn't dial it for the expansion, so it closes no peer,
/// neither one it had nor the candidate
BOOST_AUTO_TEST_CASE( peer_expansion_inbound_peer_decides_nothing_test )
{
  const uint32_t synced = 5;
  const uint32_t ahead = 10;
  const uint32_t expansion_timeout = 4;
  const std::vector< block_ptr > chain = generate_chain( synced + ahead );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2,)" +
              loopback_not_configured );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > had;
    for( const char* name : { "first peer delivering nothing", "second peer delivering nothing", "third peer delivering nothing" } )
    {
      had.push_back( make_peer( name ) );
      connect_active( *had.back() );
    }
    auto candidate = make_peer( "candidate delivering nothing" );
    name_candidate( *had.front(), *candidate, candidate->listen() );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( expansion_timeout + 15 ) ),
                           "the node did not dial the candidate" );

    auto newcomer = make_peer( "serving peer dialing the node" );
    newcomer->serve_blocks( chain );
    connect_active( *newcomer );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + ahead ), "head is " << get_block_num() );

    // past the end of the expansion, whatever ends it: the node checks once a second
    fc::usleep( fc::seconds( expansion_timeout + 2 ) );
    for( test_peer* peer : { had[ 0 ].get(), had[ 1 ].get(), had[ 2 ].get(), candidate.get(), newcomer.get() } )
      BOOST_CHECK_MESSAGE( !peer->closed(), "the node closed " << peer->hello().user_agent );
  } );
}

/// While a peer expansion runs, the default per-host limit gives way to a peer dialing the node up to the expansion's
/// target, not the desired connections: behind, with 2 peers from 127.0.0.2 and 1 from 127.0.0.3 over its 2 desired
/// connections delivering it nothing, the node dials a candidate on 127.0.0.3 once peer_expansion_timeout (6 s here)
/// passed, aiming at 7 connections. A third peer from 127.0.0.2 dialing it then is accepted past the limit: 4 of 7
/// connections are held, its host holds 3, within its share of 4 on 2 hosts and half of the 7
BOOST_AUTO_TEST_CASE( relaxed_hello_limit_follows_peer_expansion_target_test )
{
  const uint32_t synced = 5;
  const uint32_t expansion_timeout = 6;
  const std::vector< block_ptr > chain = generate_chain( synced );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2,)"
              R"("host_limit_exempt_subnets":[],"host_limit_relax_delay":0)" );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > had;
    for( const char* host : { "127.0.0.2", "127.0.0.2", "127.0.0.3" } )
    {
      had.push_back( make_peer( std::string( "peer delivering nothing from " ) + host ) );
      had.back()->connect( node_endpoint(), host );
      BOOST_REQUIRE_MESSAGE( had.back()->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the peer" );
    }
    auto candidate = make_peer( "candidate delivering nothing" );
    name_candidate( *had.front(), *candidate, candidate->listen( 0, "127.0.0.3" ) );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( expansion_timeout + 15 ) ),
                           "the node did not dial the candidate" );

    auto third = make_peer( "third peer from 127.0.0.2" );
    third->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE_MESSAGE( third->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ),
                           "the node did not take up the third peer from its host" );
    BOOST_CHECK( !third->rejection() );
  } );
}

/// F4b (T): as in F4 the node dials a serving candidate once its three peers delivered it nothing for
/// peer_expansion_timeout (4 s here); the candidate answers the node's request for block ids 3 s late. Meanwhile one of
/// the peers the node had advertises the next block and delivers it. Once the candidate delivers the rest of the chain,
/// the node closes no peer: one it had served it during the expansion
BOOST_AUTO_TEST_CASE( peer_expansion_keeps_peers_when_one_delivers_test )
{
  const uint32_t synced = 5;
  const uint32_t ahead = 10;
  const uint32_t expansion_timeout = 4;
  const std::vector< block_ptr > chain = generate_chain( synced + ahead );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2,)" +
              loopback_not_configured );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > had;
    for( const char* name : { "first peer delivering nothing", "second peer delivering nothing", "peer delivering the next block" } )
    {
      had.push_back( make_peer( name ) );
      connect_active( *had.back() );
    }
    auto candidate = make_peer( "serving candidate answering late" );
    candidate->serve_blocks( chain );
    candidate->answer_after( fetch_blockchain_item_ids_message_type, fc::seconds( 3 ) );
    name_candidate( *had.front(), *candidate, candidate->listen() );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( expansion_timeout + 15 ) ),
                           "the node did not dial the candidate" );

    test_peer& delivering = *had.back();
    delivering.provide_blocks( { chain[ synced ] } );
    delivering.advertise( block_message_type, { item_hash_t( chain[ synced ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + 1 ), "head is " << get_block_num() );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + ahead ), "head is " << get_block_num() );
    BOOST_CHECK( candidate->count( fetch_items_message_type ) != 0 );

    fc::usleep( quiet_period );
    for( test_peer* peer : { had[ 0 ].get(), had[ 1 ].get(), had[ 2 ].get(), candidate.get() } )
      BOOST_CHECK_MESSAGE( !peer->closed(), "the node closed " << peer->hello().user_agent );
  } );
}

/// F4c (T): behind, the node holds four peers over its two desired connections, none of which delivers it a block: a
/// relay connecting from 127.0.0.2, an exempt subnet here, so a peer the operator configured; a peer the relay names,
/// which the node dials; a peer behind the node that asks it for block ids, so it syncs from the node; and a fourth
/// peer. Once peer_expansion_timeout (6 s here) passed, the node dials a serving candidate the relay names and syncs the
/// chain from it; meanwhile the fourth peer advertises the block after the node's head. For that one dialed peer
/// delivering, the node closes one peer it had, and only the dialed one may be closed: the others are kept. The closed
/// peer's record in the node's peer database shows no failed attempt, and the node takes it back at once when it dials
/// the node
BOOST_AUTO_TEST_CASE( peer_expansion_spares_configured_syncing_and_advertising_peers_test )
{
  const uint32_t synced = 5;
  const uint32_t ahead = 10;
  const uint32_t expansion_timeout = 6;
  const std::vector< block_ptr > chain = generate_chain( synced + ahead );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2,)"
              R"("host_limit_exempt_subnets":["127.0.0.2"],"maximum_connections_per_host":0)" );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    auto relay = make_peer( "relay the operator configured" );
    relay->connect( node_endpoint(), "127.0.0.2" );
    BOOST_REQUIRE_MESSAGE( relay->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not take up the relay" );
    auto dialed = make_peer( "dialed peer delivering nothing" );
    const fc::ip::endpoint dialed_endpoint = dialed->listen();
    name_candidate( *relay, *dialed, dialed_endpoint );
    BOOST_REQUIRE_MESSAGE( dialed->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not dial the named peer" );
    auto syncing = make_peer( "peer behind the node syncing from it" );
    syncing->hello().last_known_block_number = 1;
    connect_active( *syncing );
    request< blockchain_item_ids_inventory_message >( *syncing, fetch_blockchain_item_ids_message( block_message_type, { block_id( 1 ) } ) );
    auto advertising = make_peer( "peer advertising the next block" );
    advertising->stop_withholding();
    advertising->answer_after( fetch_items_message_type, fc::seconds( 4 ) );
    connect_active( *advertising );

    auto candidate = make_peer( "serving candidate" );
    candidate->serve_blocks( chain );
    candidate->answer_after( fetch_blockchain_item_ids_message_type, fc::seconds( 1 ) );
    name_candidate( *relay, *candidate, candidate->listen() );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( expansion_timeout + 15 ) ),
                           "the node did not dial the candidate" );
    // as a peer that has the block does when it reaches it, while the candidate's blocks are on their way; asked for
    // the block, it answers that it doesn't have it only after the candidate delivered
    advertising->advertise( block_message_type, { item_hash_t( chain[ synced ]->get_block_id() ) } );
    BOOST_REQUIRE_MESSAGE( head_reaches( synced + ahead ), "head is " << get_block_num() );

    require_closed_with( *dialed, "nothing I could use" );
    fc::usleep( quiet_period );
    for( test_peer* kept : { relay.get(), syncing.get(), advertising.get(), candidate.get() } )
      BOOST_CHECK_MESSAGE( !kept->closed(), "the node closed " << kept->hello().user_agent );
    const std::vector< potential_peer_record > known = p2p().get_potential_peers();
    const auto record = std::find_if( known.begin(), known.end(),
                                      [&]( const potential_peer_record& r ) { return r.endpoint == dialed_endpoint; } );
    BOOST_REQUIRE_MESSAGE( record != known.end(), "the node keeps no record of the dialed peer" );
    BOOST_CHECK_EQUAL( record->number_of_failed_connection_attempts, 0u );
    BOOST_CHECK( record->last_connection_disposition != last_connection_failed );

    auto back = make_peer( "closed peer dialing again" );
    back->hello().node_id = dialed->node_id();
    back->hello().key = dialed->key();
    connect_active( *back );
    require_kept( *back );
  } );
}

/// F5 (T): on a halted chain (an idle node whose peers all have its head and nothing more) no peer can deliver the node a
/// block, also not the one whose hello claims a head past the node's. After peer_expansion_timeout (3 s here) the node
/// dials a candidate a peer names, past its four desired connections; the candidate has nothing more either, and a
/// timeout later the node closes it. The next expansion comes a whole timeout after that: a second candidate named once
/// the first is closed is dialed no sooner, and is closed in turn. The node never closes a peer it had, and never holds
/// fewer than them
BOOST_AUTO_TEST_CASE( peer_expansion_keeps_peers_on_halted_chain_test )
{
  const uint32_t synced = 5;
  const uint32_t expansion_timeout = 3;
  const std::vector< block_ptr > chain = generate_chain( synced );
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":4)" );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > peers;
    for( const char* name : { "first serving peer", "second serving peer", "third serving peer" } )
    {
      peers.push_back( make_peer( name ) );
      peers.back()->serve_blocks( chain );
      connect_active( *peers.back() );
    }
    peers.push_back( make_peer( "peer claiming a head past the node's" ) );
    peers.back()->hello().last_known_block_number = synced + 10;
    connect_active( *peers.back() );

    size_t fewest_connections = number_of_connections();
    const auto expansion = [&]( const std::string& name )
    {
      auto candidate = make_peer( name );
      candidate->serve_blocks( chain );
      name_candidate( *peers.front(), *candidate, candidate->listen() );
      const fc::time_point deadline = fc::time_point::now() + fc::seconds( 3 * expansion_timeout + 15 );
      while( !candidate->closed() && fc::time_point::now() < deadline )
      {
        fewest_connections = std::min( fewest_connections, number_of_connections() );
        fc::usleep( fc::milliseconds( 200 ) );
      }
      BOOST_REQUIRE_MESSAGE( candidate->connected(), "the node did not dial " << name );
      require_closed_with( *candidate, "you gave me none" );
      return candidate;
    };
    // the first expansion may have started before the first candidate was named
    const auto first = expansion( "first candidate" );
    const auto second = expansion( "second candidate" );
    // the node checks once a second
    BOOST_CHECK_GE( ( second->connected_at() - first->closed_at() ).count(), fc::seconds( expansion_timeout - 1 ).count() );
    BOOST_CHECK_GE( ( second->closed_at() - second->connected_at() ).count(), fc::seconds( expansion_timeout - 1 ).count() );

    for( const auto& peer : peers )
      BOOST_CHECK_MESSAGE( !peer->closed(), "the node disconnected " << peer->hello().user_agent << " on a halted chain" );
    BOOST_CHECK_EQUAL( fewest_connections, peers.size() );
    BOOST_CHECK_EQUAL( number_of_connections(), peers.size() );
  } );
}

/// F5a (T): peer expansion is on by default (90 s), and peer_expansion_timeout 0 disables it: behind, with three peers
/// that deliver it nothing over more than two desired connections, the node doesn't dial a candidate one of them names
BOOST_AUTO_TEST_CASE( peer_expansion_disabled_by_zero_test )
{
  BOOST_REQUIRE_EQUAL( graphene::net::node_configuration().peer_expansion_timeout, 90u );
  const uint32_t synced = 5;
  const std::vector< block_ptr > chain = generate_chain( synced + 5 );
  start_node( R"("peer_expansion_timeout":0,"desired_number_of_connections":2)" );
  run( [&]()
  {
    sync_node( chain, synced );
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );

    std::vector< std::unique_ptr< test_peer > > peers;
    for( const char* name : { "first peer delivering nothing", "second peer delivering nothing", "third peer delivering nothing" } )
    {
      peers.push_back( make_peer( name ) );
      connect_active( *peers.back() );
    }
    auto candidate = make_peer( "serving candidate" );
    candidate->serve_blocks( chain );
    name_candidate( *peers.front(), *candidate, candidate->listen() );
    fc::usleep( fc::seconds( 10 ) );
    BOOST_CHECK_MESSAGE( !candidate->connected(), "the node dialed the candidate" );
    for( const auto& peer : peers )
      BOOST_CHECK_MESSAGE( !peer->closed(), "the node disconnected " << peer->hello().user_agent );
  } );
}

/// F6 (T): a node in sync (it produces blocks, so its head is current) never expands, although its three peers deliver
/// it no block and one claims a head past the node's: over three peer_expansion_timeouts (3 s here) it doesn't dial a
/// candidate one of them names past its two desired connections, and closes none of them
BOOST_AUTO_TEST_CASE( peer_expansion_not_while_in_sync_test )
{
  const uint32_t expansion_timeout = 3;
  start_node( R"("peer_expansion_timeout":)" + std::to_string( expansion_timeout ) + R"(,"desired_number_of_connections":2)", true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    std::vector< std::unique_ptr< test_peer > > peers;
    for( const char* name : { "first silent peer", "second silent peer" } )
    {
      peers.push_back( make_peer( name ) );
      connect_active( *peers.back() );
    }
    peers.push_back( make_peer( "silent peer claiming a head past the node's" ) );
    peers.back()->hello().last_known_block_number = 1000;
    connect_active( *peers.back() );
    auto candidate = make_peer( "candidate" );
    name_candidate( *peers.front(), *candidate, candidate->listen() );
    fc::usleep( fc::seconds( 3 * expansion_timeout + 2 ) );
    BOOST_CHECK_MESSAGE( !candidate->connected(), "the node dialed the candidate" );
    for( const auto& peer : peers )
      BOOST_CHECK_MESSAGE( !peer->closed(), "the node disconnected " << peer->hello().user_agent );
  } );
}

/// F7 (T): a node in sync (it produces blocks) replaces a peer that for silent_peer_disconnect_timeout (5 s here) relays
/// it nothing and asks it for nothing, only answering keepalives, once it has a candidate to dial in its place: with no
/// candidate it keeps the peer for three windows; once a relaying peer names one, the silent peer is disconnected and the
/// candidate dialed. Never replaced, with the candidate there too, are a peer that advertises the node's blocks back to
/// it, a peer behind the node that syncs from it (asks for block ids and blocks), a downstream peer that only fetches
/// the blocks the node advertises, and a peer the operator added that is as silent, and longer. Six desired connections
/// leave a floor of three
BOOST_AUTO_TEST_CASE( silent_peer_replaced_in_sync_test )
{
  const uint32_t silent_timeout = 5;
  start_node( R"("silent_peer_disconnect_timeout":)" + std::to_string( silent_timeout ) + R"(,"desired_number_of_connections":6,)" +
              loopback_not_configured, true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );

    auto relaying = make_peer( "peer advertising the node's blocks back" );
    connect_in_sync( *relaying );
    auto syncing = make_peer( "peer behind the node syncing from it" );
    syncing->hello().last_known_block_number = 1;
    connect_active( *syncing );
    auto downstream = make_peer( "downstream peer fetching what the node advertises" );
    downstream->on( item_ids_inventory_message_type, []( test_peer& self, const message& m )
    {
      const item_ids_inventory_message inventory = m.as< item_ids_inventory_message >();
      if( inventory.item_type == block_message_type )
        self.send( fetch_items_message( block_message_type, inventory.item_hashes_available ) );
    } );
    connect_in_sync( *downstream );
    auto bystander = make_peer( "peer advertising the node's blocks back too" );
    connect_in_sync( *bystander );
    auto configured = make_peer( "peer the operator added answering only keepalives" );
    p2p().add_node( configured->listen() );
    BOOST_REQUIRE_MESSAGE( configured->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ), "the node did not dial the added peer" );
    auto silent = make_peer( "peer answering only keepalives" );
    connect_active( *silent );
    const fc::time_point silent_taken_up = fc::time_point::now();

    // once a second: the relaying peers advertise the node's head, the syncing peer asks for block ids and a block
    const auto exchange = [&]()
    {
      const block_id_type head = head_block_id();
      relaying->advertise( block_message_type, { head } );
      bystander->advertise( block_message_type, { head } );
      syncing->send( fetch_blockchain_item_ids_message( block_message_type, { block_id( 1 ) } ) );
      syncing->request_blocks( { head } );
      fc::usleep( fc::seconds( 1 ) );
    };
    const fc::time_point kept_until = silent_taken_up + fc::seconds( 3 * silent_timeout );
    while( fc::time_point::now() < kept_until )
      exchange();
    BOOST_REQUIRE_MESSAGE( !silent->closed(), "the node disconnected the silent peer with no candidate to replace it" );

    auto candidate = make_peer( "candidate" );
    const fc::ip::endpoint candidate_endpoint = candidate->listen();
    address_message addresses;
    addresses.addresses.emplace_back( candidate_endpoint, fc::time_point_sec( fc::time_point::now() ), fc::microseconds(), candidate->node_id(),
                                      peer_connection_direction::outbound, firewalled_state::not_firewalled );
    relaying->send( addresses );
    const fc::time_point deadline = fc::time_point::now() + reply_timeout;
    while( !silent->closed() && fc::time_point::now() < deadline )
      exchange();
    require_closed_with( *silent, "relayed me nothing" );
    BOOST_REQUIRE_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the candidate" );

    // a window more with the candidate taken up: the floor is three, so only the rule keeps the others
    const fc::time_point watched_until = fc::time_point::now() + fc::seconds( silent_timeout + 2 );
    while( fc::time_point::now() < watched_until )
      exchange();
    for( test_peer* kept : { relaying.get(), syncing.get(), downstream.get(), bystander.get(), configured.get() } )
    {
      BOOST_CHECK_MESSAGE( !kept->closed(), "the node closed the connection to " << kept->hello().user_agent );
      BOOST_CHECK( node_lists( *kept ) );
    }
    BOOST_CHECK( syncing->count( blockchain_item_ids_inventory_message_type ) != 0 );
    BOOST_CHECK( !downstream->blocks_received().empty() );
  } );
}

/// F7a (T): a node in sync holding three peers over its two desired connections keeps a peer that relays it nothing and
/// asks it for nothing for three silent_peer_disconnect_timeouts (3 s here), although a relaying peer names a candidate:
/// over the desired connections the connect loop dials no candidate in its place, so the peer would only be dropped
BOOST_AUTO_TEST_CASE( silent_peer_kept_over_desired_test )
{
  const uint32_t silent_timeout = 3;
  start_node( R"("silent_peer_disconnect_timeout":)" + std::to_string( silent_timeout ) + R"(,"desired_number_of_connections":2,)" +
              loopback_not_configured, true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    std::vector< std::unique_ptr< test_peer > > relaying;
    for( const char* name : { "first peer advertising the node's blocks back", "second peer advertising the node's blocks back" } )
    {
      relaying.push_back( make_peer( name ) );
      connect_in_sync( *relaying.back() );
    }
    auto silent = make_peer( "peer answering only keepalives" );
    connect_active( *silent );
    auto candidate = make_peer( "candidate" );
    name_candidate( *relaying.front(), *candidate, candidate->listen() );

    const fc::time_point watched_until = fc::time_point::now() + fc::seconds( 3 * silent_timeout );
    while( fc::time_point::now() < watched_until )
    {
      for( const auto& peer : relaying )
        peer->advertise( block_message_type, { head_block_id() } );
      fc::usleep( fc::seconds( 1 ) );
    }
    BOOST_CHECK_MESSAGE( !silent->closed(), "the node disconnected the silent peer over its desired connections" );
    BOOST_CHECK_MESSAGE( !candidate->connected(), "the node dialed the candidate" );
    for( const auto& peer : relaying )
      BOOST_CHECK( !peer->closed() );
  } );
}

/// F7b (T): a producing node holding its three desired connections stops producing for over a minute, so its head
/// falls behind; its peers relay it nothing and ask it for nothing, only answering keepalives, and one names a
/// candidate. When the node produces again, its first block doesn't make the peers silent: silence counts only since
/// its head became current, so for silent_peer_disconnect_timeout (5 s here) it replaces none; after that it replaces
/// one, down to its floor of two, and dials the candidate
BOOST_AUTO_TEST_CASE( silent_peer_not_found_at_first_block_after_halt_test )
{
  const uint32_t silent_timeout = 5;
  start_node( R"("silent_peer_disconnect_timeout":)" + std::to_string( silent_timeout ) + R"(,"desired_number_of_connections":3,)"
              R"("peer_expansion_timeout":0,)" + loopback_not_configured, true );
  run( [&]()
  {
    fc::sleep_until( get_genesis_time() + HIVE_BLOCK_INTERVAL );
    wait_for_block_num( 1 );
    stop_block_production();
    std::vector< std::unique_ptr< test_peer > > peers;
    for( const char* name : { "first silent peer", "second silent peer", "third silent peer" } )
    {
      peers.push_back( make_peer( name ) );
      connect_active( *peers.back() );
    }
    const auto head_time = [&]()
    {
      fc::time_point_sec time;
      db->with_read_lock( [&]() { time = db->head_block_time(); } );
      return fc::time_point( time );
    };
    BOOST_REQUIRE( wait_until( [&]() { return head_time() < fc::time_point::now() - fc::seconds( GRAPHENE_NET_HEAD_BEHIND_SEC + 2 ); },
                               fc::seconds( GRAPHENE_NET_HEAD_BEHIND_SEC + 30 ) ) );
    // named only now: with a candidate, peers silent while the head was still current would be replaced
    auto candidate = make_peer( "candidate" );
    name_candidate( *peers.front(), *candidate, candidate->listen() );
    fc::usleep( quiet_period );
    const uint32_t halted_at = get_block_num();
    db->with_write_lock( [&]() { witness_plugin->set_witnesses( { "initminer" } ); } );
    wait_for_block_num( halted_at + 1 );
    const fc::time_point resumed = fc::time_point::now();

    const auto closed = [&]()
    {
      return std::count_if( peers.begin(), peers.end(), []( const std::unique_ptr< test_peer >& peer ) { return peer->closed(); } );
    };
    // the node checks once a second
    while( fc::time_point::now() < resumed + fc::seconds( silent_timeout - 2 ) )
    {
      BOOST_REQUIRE_MESSAGE( closed() == 0, "the node found a peer silent at its first block after the halt" );
      fc::usleep( fc::milliseconds( 200 ) );
    }
    BOOST_REQUIRE_MESSAGE( wait_until( [&]() { return closed() != 0; }, reply_timeout ), "the node replaced no silent peer" );
    for( const auto& peer : peers )
      if( peer->closed() )
        require_closed_with( *peer, "relayed me nothing" );
    BOOST_CHECK_EQUAL( closed(), 1 );
    BOOST_CHECK_MESSAGE( candidate->wait_for( fetch_blockchain_item_ids_message_type, fc::seconds( 30 ) ), "the node did not dial the candidate" );
  } );
}

/// F8: a node connected to node id X (here an inbound peer from 127.0.0.1) dials X's other address (127.0.0.2, as an
/// IPv6 address of a dual-stack seed would be) once, when a peer names it; the duplicate connection is rejected as
/// already_connected, by the node when X orders after its id and by X when X orders before it. While X stays connected
/// the node doesn't dial that address again, although a peer keeps naming it and the retry delay of such a rejection
/// is peer_connection_retry_timeout (1 s here); once X's connection is gone, the node dials it again
BOOST_AUTO_TEST_CASE( connected_node_address_not_redialed_test )
{
  start_node( R"("peer_connection_retry_timeout":1)" );
  run( [&]()
  {
    node_id_t node_id;
    {
      auto probe = make_peer( "probe" );
      connect_active( *probe );
      node_id = probe->node_hello()->user_data[ "node_id" ].as< node_id_t >();
    }
    BOOST_REQUIRE( wait_until( [&]() { return number_of_connections() == 0; }, reply_timeout ) );
    // ids compare bytewise: the next and the previous number order after and before the node's id
    node_id_t higher = node_id;
    for( size_t i = sizeof( higher.data ); i-- > 0 && ++reinterpret_cast< unsigned char& >( higher.data[ i ] ) == 0; )
      ;
    node_id_t lower = node_id;
    for( size_t i = sizeof( lower.data ); i-- > 0 && reinterpret_cast< unsigned char& >( lower.data[ i ] )-- == 0; )
      ;
    BOOST_REQUIRE( lower < node_id && node_id < higher );

    auto relay = make_peer( "relay" );
    connect_active( *relay );
    uint16_t port = 0;
    for( const node_id_t& id : { higher, lower } )
      BOOST_TEST_CONTEXT( ( id < node_id ? "lower" : "higher" ) << " id than the node's" )
      {
        const bool peer_rejects = id < node_id;
        const fc::ecc::private_key node_x_key = fc::ecc::private_key::generate();
        const auto other_address = [&]( const std::string& name, bool rejects )
        {
          auto peer = make_peer( name );
          peer->hello().node_id = id;
          peer->hello().key = node_x_key;
          if( rejects )
            peer->on( hello_message_type, []( test_peer& self, const message& )
            {
              self.send( connection_rejected_message( "test peer", GRAPHENE_NET_PROTOCOL_VERSION, self.endpoint(),
                                                      rejection_reason_code::already_connected, "already connected" ) );
            } );
          port = peer->listen( port, "127.0.0.2" ).port();
          return peer;
        };
        auto connected = make_peer( "node X" );
        connected->hello().node_id = id;
        connected->hello().key = node_x_key;
        connect_active( *connected );

        auto alias = other_address( "node X at its other address", peer_rejects );
        const fc::ip::endpoint alias_endpoint( fc::ip::address( "127.0.0.2" ), port );
        const auto name_alias = [&]()
        {
          address_message relayed;
          relayed.addresses.emplace_back( alias_endpoint, fc::time_point_sec( fc::time_point::now() ), fc::microseconds( 0 ), id,
                                          peer_connection_direction::inbound, firewalled_state::not_firewalled );
          relay->send( relayed );
          fc::usleep( fc::milliseconds( 250 ) );
        };
        fc::time_point deadline = fc::time_point::now() + fc::seconds( 30 );
        while( !alias->connected() && fc::time_point::now() < deadline )
          name_alias();
        BOOST_REQUIRE_MESSAGE( alias->connected(), "the node did not dial the other address" );
        BOOST_REQUIRE( alias->wait_closed( reply_timeout ) );
        if( peer_rejects )
          require_closed_with( *alias, "You rejected my connection request" );
        else
          BOOST_CHECK( alias->rejection() && alias->rejection()->reason_code == rejection_reason_code::already_connected );
        alias.reset();

        // the old code redialed within a retry delay and a connect loop pass, about 2 s
        auto again = other_address( "node X at its other address again", peer_rejects );
        const fc::time_point watched_until = fc::time_point::now() + fc::seconds( 8 );
        while( fc::time_point::now() < watched_until )
          name_alias();
        BOOST_CHECK_MESSAGE( !again->connected(), "the node dialed the other address of a connected node again" );
        BOOST_CHECK( node_lists( *connected ) );
        again.reset();

        auto after = other_address( "node X at its other address after its connection closed", false );
        connected->close();
        BOOST_REQUIRE( wait_until( [&]() { return !node_lists( *connected ); }, reply_timeout ) );
        deadline = fc::time_point::now() + fc::seconds( GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC + 10 );
        while( !after->connected() && fc::time_point::now() < deadline )
          name_alias();
        BOOST_REQUIRE_MESSAGE( after->connected(), "the node did not dial the other address once the node's connection closed" );
        BOOST_CHECK( after->wait_for( fetch_blockchain_item_ids_message_type, reply_timeout ) );
        after->close();
        BOOST_REQUIRE( wait_until( [&]() { return !node_lists( *after ); }, reply_timeout ) );
      }
    require_kept( *relay );
  } );
}

BOOST_AUTO_TEST_SUITE_END()

#endif
