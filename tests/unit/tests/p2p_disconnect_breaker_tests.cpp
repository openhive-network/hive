#include <boost/test/unit_test.hpp>

#include <graphene/net/config.hpp>
#include <graphene/net/node.hpp>
#include <graphene/net/peer_connection.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

using graphene::net::block_request_deadline;
using graphene::net::block_source_candidate;
using graphene::net::choose_block_source;
using graphene::net::disconnect_breaker;
using graphene::net::item_id;
using graphene::net::node_id_t;
using graphene::net::peer_connection;
using graphene::net::transaction_busy_time;
using graphene::net::unavailable_answers;
using graphene::net::unavailable_item_strikes;

namespace {

const fc::time_point start = fc::time_point::from_iso_string( "2026-11-09T00:00:00" );

disconnect_breaker invalid_block_breaker()
{
  return disconnect_breaker( GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT,
                             fc::seconds( GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_WINDOW_SEC ) );
}

disconnect_breaker block_body_mismatch_breaker()
{
  return disconnect_breaker( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT,
                             fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC ) );
}

} // namespace

BOOST_AUTO_TEST_SUITE( p2p_disconnect_breaker_tests )

/// Up to the threshold every disconnect goes ahead; beyond it, within the window, they are refused.
BOOST_AUTO_TEST_CASE( trips_after_threshold_within_window )
{
  disconnect_breaker breaker = block_body_mismatch_breaker();
  for( uint32_t i = 0; i < GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT; ++i )
    BOOST_CHECK( !breaker.tripped( start + fc::seconds( i ) ) );
  BOOST_CHECK( breaker.tripped( start + fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT ) ) );
  BOOST_CHECK( breaker.tripped( start + fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT + 1 ) ) );
}

/// Refused disconnects are not recorded, so once the recorded ones leave the window disconnects resume.
BOOST_AUTO_TEST_CASE( resets_when_window_drains )
{
  disconnect_breaker breaker = block_body_mismatch_breaker();
  for( uint32_t i = 0; i < GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT; ++i )
    BOOST_CHECK( !breaker.tripped( start ) );
  BOOST_CHECK( breaker.tripped( start + fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC ) ) );
  BOOST_CHECK( !breaker.tripped( start + fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC ) + fc::microseconds( 1 ) ) );
}

/// A burst of block-body mismatches trips only its own breaker: the invalid-block breaker, kept separately by
/// the node, still has its whole budget.
BOOST_AUTO_TEST_CASE( breakers_count_independently )
{
  disconnect_breaker mismatch_breaker = block_body_mismatch_breaker();
  disconnect_breaker invalid_breaker = invalid_block_breaker();
  for( uint32_t i = 0; i < GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT; ++i )
    BOOST_CHECK( !mismatch_breaker.tripped( start ) );
  BOOST_CHECK( mismatch_breaker.tripped( start ) );

  for( uint32_t i = 0; i < GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT; ++i )
    BOOST_CHECK( !invalid_breaker.tripped( start ) );
  BOOST_CHECK( invalid_breaker.tripped( start ) );
}

/// Of a deprioritized and a normal peer that both advertised a block, the normal one is asked, wherever it ranks.
BOOST_AUTO_TEST_CASE( block_source_prefers_peer_not_deprioritized )
{
  const std::vector<block_source_candidate> candidates{ { true, true }, { false, true } };
  BOOST_CHECK( choose_block_source( candidates ) == std::optional<size_t>( 1 ) );

  const std::vector<block_source_candidate> reversed{ { false, true }, { true, true } };
  BOOST_CHECK( choose_block_source( reversed ) == std::optional<size_t>( 0 ) );
}

/// Among peers that aren't deprioritized the load order is kept: the first available one is asked.
BOOST_AUTO_TEST_CASE( block_source_keeps_load_order )
{
  const std::vector<block_source_candidate> candidates{ { true, true }, { false, false }, { false, true }, { false, true } };
  BOOST_CHECK( choose_block_source( candidates ) == std::optional<size_t>( 2 ) );
}

/// A deprioritized peer that is the only one to have advertised the block is still asked: the node is never isolated.
BOOST_AUTO_TEST_CASE( block_source_falls_back_to_only_advertiser )
{
  const std::vector<block_source_candidate> only{ { true, true } };
  BOOST_CHECK( choose_block_source( only ) == std::optional<size_t>( 0 ) );

  const std::vector<block_source_candidate> several{ { true, false }, { true, true }, { true, true } };
  BOOST_CHECK( choose_block_source( several ) == std::optional<size_t>( 1 ) );
}

/// While a normal peer that advertised the block can't take a request yet, the block waits for it rather than
/// going to a deprioritized peer.
BOOST_AUTO_TEST_CASE( block_source_waits_for_busy_preferred_peer )
{
  const std::vector<block_source_candidate> candidates{ { true, true }, { false, false } };
  BOOST_CHECK( !choose_block_source( candidates ) );
}

/// When every advertiser is deprioritized they are ranked as the others are: one that delivered a block before
/// first, then an idle one, wherever they come
BOOST_AUTO_TEST_CASE( block_source_ranks_deprioritized_peers_alike )
{
  const block_source_candidate unproven_busy{ true, true, false, false };
  const block_source_candidate unproven_idle{ true, true, true, false };
  const block_source_candidate proven_busy{ true, true, false, true };
  const block_source_candidate proven_blocked{ true, false, true, true };
  BOOST_CHECK( choose_block_source( { unproven_busy, proven_busy } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { unproven_busy, unproven_idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { unproven_idle, proven_busy, unproven_busy } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_blocked, unproven_busy } ) == std::optional<size_t>( 1 ) );
}

/// Nobody to ask: no advertiser, or only advertisers that can't take a request.
BOOST_AUTO_TEST_CASE( block_source_none_available )
{
  BOOST_CHECK( !choose_block_source( {} ) );
  const std::vector<block_source_candidate> busy{ { true, false } };
  BOOST_CHECK( !choose_block_source( busy ) );
}

/// Of two peers that advertised a block, one with transactions outstanding and one idle, the idle one is asked
/// whichever comes first: the other would send the block only after the replies it owes us.
BOOST_AUTO_TEST_CASE( block_source_prefers_idle_peer_over_one_with_transactions_outstanding )
{
  const block_source_candidate with_transactions{ false, true, false };
  const block_source_candidate idle{ false, true, true };
  BOOST_CHECK( choose_block_source( { with_transactions, idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { idle, with_transactions } ) == std::optional<size_t>( 0 ) );
  BOOST_CHECK( choose_block_source( { with_transactions, with_transactions, idle } ) == std::optional<size_t>( 2 ) );
}

/// Without an idle advertiser that can take the request, a peer with transactions outstanding is still asked rather
/// than the block waiting for one to go idle; a deprioritized idle peer doesn't count as one.
BOOST_AUTO_TEST_CASE( block_source_asks_peer_with_transactions_outstanding_when_no_idle_one_can_be )
{
  const block_source_candidate with_transactions{ false, true, false };
  const block_source_candidate blocked{ false, false, false };
  const block_source_candidate deprioritized_idle{ true, true, true };
  BOOST_CHECK( choose_block_source( { with_transactions } ) == std::optional<size_t>( 0 ) );
  BOOST_CHECK( choose_block_source( { blocked, with_transactions } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { deprioritized_idle, with_transactions } ) == std::optional<size_t>( 1 ) );
}

/// A peer that delivered us a block before is asked before one that never did, idle or not: a peer may advertise
/// blocks only to be asked for them and withhold them.  Among peers alike in that, the idle one still goes first, and a
/// deprioritized peer still only when no other peer advertised the block
BOOST_AUTO_TEST_CASE( block_source_prefers_peer_that_delivered_a_block )
{
  const block_source_candidate unproven_idle{ false, true, true, false };
  const block_source_candidate proven_idle{ false, true, true, true };
  const block_source_candidate proven_with_transactions{ false, true, false, true };
  const block_source_candidate proven_blocked{ false, false, true, true };
  const block_source_candidate proven_deprioritized{ true, true, true, true };
  BOOST_CHECK( choose_block_source( { unproven_idle, proven_with_transactions } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { unproven_idle, proven_with_transactions, proven_idle } ) == std::optional<size_t>( 2 ) );
  BOOST_CHECK( choose_block_source( { proven_idle, unproven_idle } ) == std::optional<size_t>( 0 ) );
  // a proven peer that can't take a request now doesn't hold the block back from one that can
  BOOST_CHECK( choose_block_source( { proven_blocked, unproven_idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_deprioritized, unproven_idle } ) == std::optional<size_t>( 1 ) );
}

/// The ranking in full: delivered and idle, delivered with transactions outstanding, never delivered and idle, never
/// delivered with transactions outstanding, whichever order they come in
BOOST_AUTO_TEST_CASE( block_source_ranks_delivered_then_idle )
{
  const block_source_candidate proven_idle{ false, true, true, true };
  const block_source_candidate proven_busy{ false, true, false, true };
  const block_source_candidate unproven_idle{ false, true, true, false };
  const block_source_candidate unproven_busy{ false, true, false, false };
  BOOST_CHECK( choose_block_source( { unproven_busy, unproven_idle, proven_busy, proven_idle } ) == std::optional<size_t>( 3 ) );
  BOOST_CHECK( choose_block_source( { unproven_busy, unproven_idle, proven_busy } ) == std::optional<size_t>( 2 ) );
  BOOST_CHECK( choose_block_source( { unproven_busy, unproven_idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { unproven_busy } ) == std::optional<size_t>( 0 ) );
}

/// A peer that advertises only blocks is never asked for transactions, so it has nothing outstanding; it ranks as busy,
/// so it doesn't outrank a proven relay we keep busy with transaction requests, while an idle relay outranks it
BOOST_AUTO_TEST_CASE( block_only_advertiser_does_not_outrank_busy_relay )
{
  auto block_only = peer_connection::make_shared( nullptr );
  BOOST_REQUIRE( block_only->idle() );
  const fc::time_point now = fc::time_point::now();
  const block_source_candidate proven_block_only{ false, true, block_only->idle_block_source( now ), true };
  const block_source_candidate proven_busy_relay{ false, true, false, true };
  const block_source_candidate proven_idle_relay{ false, true, true, true };
  BOOST_CHECK( choose_block_source( { proven_busy_relay, proven_block_only } ) == std::optional<size_t>( 0 ) );
  BOOST_CHECK( choose_block_source( { proven_block_only, proven_idle_relay } ) == std::optional<size_t>( 1 ) );
}

/// A peer ranks as an idle block source only while nothing is outstanding with it and it advertised transactions to
/// us within the inventory window
BOOST_AUTO_TEST_CASE( idle_block_source_needs_recent_transaction_advertisements )
{
  auto peer = peer_connection::make_shared( nullptr );
  const fc::time_point now = fc::time_point::now();
  BOOST_CHECK( !peer->idle_block_source( now ) );

  peer->last_transaction_advertisement_time = now;
  BOOST_CHECK( peer->idle_block_source( now ) );
  const fc::microseconds window = fc::minutes( GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES );
  BOOST_CHECK( peer->idle_block_source( now + window - fc::microseconds( 1 ) ) );
  BOOST_CHECK( !peer->idle_block_source( now + window ) );

  peer->items_requested_from_peer.insert( graphene::net::item_id( graphene::net::trx_message_type, fc::ripemd160::hash( std::string( "t" ) ) ), now );
  BOOST_CHECK( !peer->idle_block_source( now ) );
}

/// A block's first request has GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS to deliver before a second source is
/// asked, the second one GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS, each later one twice the one before: three withholders
/// in a row cost 0.4 + 1 + 2 s
BOOST_AUTO_TEST_CASE( block_request_deadlines_double )
{
  static_assert( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS == 400 );
  static_assert( GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS == 1000 );
  static_assert( GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK == 3 );
  const fc::microseconds timeout = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
  BOOST_CHECK( block_request_deadline( 0, timeout ) == fc::milliseconds( 400 ) );
  BOOST_CHECK( block_request_deadline( 1, timeout ) == fc::seconds( 1 ) );
  BOOST_CHECK( block_request_deadline( 2, timeout ) == fc::seconds( 2 ) );
  BOOST_CHECK( block_request_deadline( 3, timeout ) == fc::seconds( 4 ) );
}

/// No deadline is longer than the request timeout: a request past it no longer counts, so a deadline beyond it would
/// keep the block waiting for nothing
BOOST_AUTO_TEST_CASE( block_request_deadlines_end_at_the_request_timeout )
{
  static_assert( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS == 6 );
  const fc::microseconds timeout = fc::seconds( GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS );
  BOOST_CHECK( block_request_deadline( 4, timeout ) == timeout );
  BOOST_CHECK( block_request_deadline( 40, timeout ) == timeout );
  BOOST_CHECK( block_request_deadline( 2, fc::milliseconds( 1500 ) ) == fc::milliseconds( 1500 ) );
  BOOST_CHECK( block_request_deadline( 0, fc::milliseconds( 300 ) ) == fc::milliseconds( 300 ) );
}

/// A block's sources are ranked by speed before idleness: of the proven ones, a measured one that is not slow is asked
/// first, then an unmeasured one, then a slow one, and of those alike the idle one, then the lowest delivery time.  Being
/// proven still comes first, and a faster source that can't take a request doesn't hold the block
BOOST_AUTO_TEST_CASE( block_sources_ranked_by_speed_then_idleness )
{
  const fc::microseconds fast = fc::milliseconds( 20 );
  const fc::microseconds slower = fc::milliseconds( 60 );
  const fc::microseconds holding = fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS - 50 );
  BOOST_REQUIRE( !graphene::net::is_slow_block_source( slower, fast ) );
  BOOST_REQUIRE( graphene::net::is_slow_block_source( holding, fast ) );
  const block_source_candidate proven_slow_idle{ false, true, true, true, holding, true };
  const block_source_candidate proven_slower_idle{ false, true, true, true, slower, false };
  const block_source_candidate proven_fast_idle{ false, true, true, true, fast, false };
  const block_source_candidate proven_fast_busy{ false, true, false, true, fast, false };
  const block_source_candidate proven_unmeasured_idle{ false, true, true, true, std::nullopt, false };
  const block_source_candidate proven_unmeasured_busy{ false, true, false, true, std::nullopt, false };
  BOOST_CHECK( choose_block_source( { proven_slow_idle, proven_fast_busy } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_unmeasured_idle, proven_fast_busy } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_slow_idle, proven_unmeasured_busy } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_unmeasured_busy, proven_unmeasured_idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_slower_idle, proven_fast_idle, proven_slow_idle } ) == std::optional<size_t>( 1 ) );
  BOOST_CHECK( choose_block_source( { proven_fast_idle, proven_slower_idle } ) == std::optional<size_t>( 0 ) );
  BOOST_CHECK( choose_block_source( { proven_fast_busy, proven_fast_busy } ) == std::optional<size_t>( 0 ) );
  const block_source_candidate proven_fast_blocked{ false, false, true, true, fast, false };
  BOOST_CHECK( choose_block_source( { proven_slower_idle, proven_fast_blocked } ) == std::optional<size_t>( 0 ) );
  const block_source_candidate unproven_fast_idle{ false, true, true, false, fast, false };
  BOOST_CHECK( choose_block_source( { unproven_fast_idle, proven_slow_idle } ) == std::optional<size_t>( 1 ) );
}

/// A source is slow next to the fastest connected proven peer when its average is more than
/// GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR times that one's plus GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS, whatever the
/// first request's deadline: one that holds each block just under it is slow next to one that delivers in 20 ms
BOOST_AUTO_TEST_CASE( slow_block_source_judged_against_the_fastest )
{
  static_assert( GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR == 2 );
  static_assert( GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS == 50 );
  const fc::microseconds fast = fc::milliseconds( 20 );
  BOOST_CHECK( !graphene::net::is_slow_block_source( fc::milliseconds( 90 ), fast ) );
  BOOST_CHECK( graphene::net::is_slow_block_source( fc::milliseconds( 90 ) + fc::microseconds( 1 ), fast ) );
  BOOST_CHECK( graphene::net::is_slow_block_source( fc::milliseconds( GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS - 10 ), fast ) );
  BOOST_CHECK( !graphene::net::is_slow_block_source( fast, fast ) );
  // peers that all deliver within tens of ms are not slow next to each other
  BOOST_CHECK( !graphene::net::is_slow_block_source( fc::milliseconds( 45 ), fc::milliseconds( 5 ) ) );
  BOOST_CHECK( graphene::net::is_slow_block_source( fc::milliseconds( 900 ), fc::milliseconds( 400 ) ) );
}

/// The median the delivery averages decay towards: the middle one, or the mean of the middle two
BOOST_AUTO_TEST_CASE( median_block_delivery_time_of_the_averages )
{
  using graphene::net::median_block_delivery_time;
  BOOST_CHECK( !median_block_delivery_time( {} ) );
  BOOST_CHECK( median_block_delivery_time( { fc::milliseconds( 30 ) } ) == fc::milliseconds( 30 ) );
  BOOST_CHECK( median_block_delivery_time( { fc::milliseconds( 350 ), fc::milliseconds( 20 ) } ) == fc::milliseconds( 185 ) );
  BOOST_CHECK( median_block_delivery_time( { fc::milliseconds( 350 ), fc::milliseconds( 20 ), fc::milliseconds( 40 ) } ) ==
               fc::milliseconds( 40 ) );
  BOOST_CHECK( median_block_delivery_time( { fc::milliseconds( 7 ), fc::milliseconds( 350 ), fc::milliseconds( 20 ), fc::milliseconds( 40 ) } ) ==
               fc::milliseconds( 30 ) );
}

/// The running average delivery time: none until a copy is counted, then the first copy in full and each later one one
/// part in GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT.  Without a copy it moves halfway towards the neutral value for
/// every GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC, from above or below, and stays put without one: a slow source is
/// taken for a typical one in time, never for a faster one, and a fast one for no faster than typical
BOOST_AUTO_TEST_CASE( block_delivery_average_decays_towards_the_neutral_value )
{
  static_assert( GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT == 4 );
  const std::optional<fc::microseconds> neutral = fc::milliseconds( 200 );
  graphene::net::block_delivery_average average;
  BOOST_CHECK( !average.average( start, neutral ) );
  BOOST_CHECK( !average.recorded() );

  average.record( fc::milliseconds( 875 ), start, neutral );
  BOOST_CHECK( average.average( start, neutral ) == fc::milliseconds( 875 ) );
  average.record( fc::milliseconds( 75 ), start, neutral );
  BOOST_CHECK( average.average( start, neutral ) == fc::milliseconds( 675 ) );
  BOOST_CHECK( average.recorded() == fc::milliseconds( 675 ) );

  const fc::microseconds half_life = fc::seconds( GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC );
  const int64_t decayed = average.average( start + half_life, neutral )->count();
  BOOST_CHECK_LE( std::abs( decayed - ( fc::milliseconds( 200 ).count() + fc::milliseconds( 475 ).count() / 2 ) ), 1 );
  const fc::microseconds long_after( half_life.count() * 40 );
  BOOST_CHECK_LE( std::abs( average.average( start + long_after, neutral )->count() - fc::milliseconds( 200 ).count() ), 1 );
  BOOST_CHECK( average.average( start + long_after, std::nullopt ) == fc::milliseconds( 675 ) );
  BOOST_CHECK( average.recorded() == fc::milliseconds( 675 ) );

  // a new copy counts against what is left of the average
  average.record( fc::milliseconds( 75 ), start + half_life, neutral );
  BOOST_CHECK_LE( std::abs( average.average( start + half_life, neutral )->count() - ( decayed + ( fc::milliseconds( 75 ).count() - decayed ) / 4 ) ), 1 );

  graphene::net::block_delivery_average fast;
  fast.record( fc::milliseconds( 20 ), start, neutral );
  const int64_t risen = fast.average( start + half_life, neutral )->count();
  BOOST_CHECK_LE( std::abs( risen - fc::milliseconds( 110 ).count() ), 1 );
}

/// Not-available strikes decay: three answers spread over 30 minutes leave the peer short of the limit, three
/// within a minute reach it
BOOST_AUTO_TEST_CASE( unavailable_item_strikes_decay )
{
  static_assert( GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES == 3 );
  unavailable_item_strikes spread;
  for( int minute : { 0, 15, 30 } )
  {
    const fc::time_point now = start + fc::minutes( minute );
    BOOST_CHECK( spread.record( now ) );
    BOOST_CHECK( !spread.exhausted( now ) );
  }

  unavailable_item_strikes close;
  BOOST_CHECK( close.record( start ) );
  BOOST_CHECK( close.record( start + fc::seconds( 25 ) ) );
  BOOST_CHECK( !close.exhausted( start + fc::seconds( 25 ) ) );
  BOOST_CHECK( close.record( start + fc::seconds( 50 ) ) );
  BOOST_CHECK( close.exhausted( start + fc::seconds( 50 ) ) );
}

/// Each strike is forgotten a decay interval after it was made, whenever the next one comes: strikes just under an
/// interval apart never add up to the limit, which they did when a new strike restarted the decay clock
BOOST_AUTO_TEST_CASE( unavailable_item_strikes_decay_continuously )
{
  const fc::microseconds decay = fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC );
  const fc::microseconds apart = decay - fc::seconds( 1 );
  unavailable_item_strikes strikes;
  for( int i = 0; i < 6; ++i )
  {
    const fc::time_point now = start + fc::microseconds( apart.count() * i );
    BOOST_CHECK( strikes.record( now ) );
    BOOST_CHECK_EQUAL( strikes.count( now ), uint32_t( std::min( i + 1, 2 ) ) );
    BOOST_CHECK( !strikes.exhausted( now ) );
  }

  // and the count reported between strikes is the decayed one
  unavailable_item_strikes reported;
  BOOST_CHECK( reported.record( start ) );
  BOOST_CHECK( reported.record( start + fc::minutes( 5 ) ) );
  BOOST_CHECK_EQUAL( reported.count( start + decay - fc::seconds( 1 ) ), 2u );
  BOOST_CHECK_EQUAL( reported.count( start + decay ), 1u );
  BOOST_CHECK_EQUAL( reported.count( start + fc::minutes( 5 ) + decay ), 0u );
}

/// Answers within a demotion of the strike they follow are no new strike; each strike is forgotten a decay interval
/// after it was made, and a delivery clears them all
BOOST_AUTO_TEST_CASE( unavailable_item_strikes_counting )
{
  const fc::microseconds demotion = fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC );
  const fc::microseconds decay = fc::seconds( GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC );
  unavailable_item_strikes strikes;
  BOOST_CHECK( strikes.record( start ) );
  BOOST_CHECK( !strikes.record( start + demotion - fc::microseconds( 1 ) ) );
  BOOST_CHECK_EQUAL( strikes.count( start + demotion - fc::microseconds( 1 ) ), 1u );
  BOOST_CHECK( strikes.record( start + demotion ) );
  BOOST_CHECK_EQUAL( strikes.count( start + demotion ), 2u );
  // an interval after the first: that one forgotten, one new
  BOOST_CHECK( strikes.record( start + decay ) );
  BOOST_CHECK_EQUAL( strikes.count( start + decay ), 2u );
  const fc::microseconds twice( decay.count() * 2 );
  // an interval after the last: all forgotten, one new
  BOOST_CHECK( strikes.record( start + twice ) );
  BOOST_CHECK_EQUAL( strikes.count( start + twice ), 1u );

  strikes.clear( start + twice );
  BOOST_CHECK_EQUAL( strikes.count( start + twice ), 0u );
  BOOST_CHECK( strikes.last_cleared() == start + twice );
}

namespace {

node_id_t node_id( unsigned char n )
{
  node_id_t id;
  for( auto& byte : id.data )
    byte = n;
  return id;
}

item_id transaction_item( const std::string& name )
{
  return item_id( graphene::net::trx_message_type, fc::ripemd160::hash( name ) );
}

std::vector<node_id_t> peers_of( const std::vector<unavailable_answers::answer>& answers )
{
  std::vector<node_id_t> peers;
  for( const unavailable_answers::answer& answer : answers )
    peers.push_back( answer.peer );
  return peers;
}

} // namespace

/// The not-available answers given for an item are taken, oldest first, when it is delivered, and only once; the
/// answers for other items stay
BOOST_AUTO_TEST_CASE( unavailable_answers_taken_on_delivery )
{
  unavailable_answers answers;
  const item_id withheld = transaction_item( "withheld" );
  const item_id other = transaction_item( "other" );
  answers.record( withheld, node_id( 1 ), start );
  answers.record( other, node_id( 3 ), start + fc::seconds( 1 ) );
  answers.record( withheld, node_id( 2 ), start + fc::seconds( 2 ) );
  BOOST_CHECK_EQUAL( answers.size(), 3u );

  const std::vector<unavailable_answers::answer> taken = answers.take( withheld, start + fc::seconds( 5 ) );
  BOOST_CHECK( peers_of( taken ) == std::vector<node_id_t>( { node_id( 1 ), node_id( 2 ) } ) );
  BOOST_CHECK( taken.front().answered == start );
  BOOST_CHECK( taken.back().answered == start + fc::seconds( 2 ) );
  BOOST_CHECK( answers.take( withheld, start + fc::seconds( 5 ) ).empty() );
  BOOST_CHECK( peers_of( answers.take( other, start + fc::seconds( 5 ) ) ) == std::vector<node_id_t>( { node_id( 3 ) } ) );
  BOOST_CHECK_EQUAL( answers.size(), 0u );
}

/// An answer for an item nobody delivers within GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC is forgotten: a delivery
/// after that finds none
BOOST_AUTO_TEST_CASE( unavailable_answers_forgotten_after_lifetime )
{
  const fc::microseconds lifetime = fc::seconds( GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC );
  unavailable_answers answers;
  const item_id kept = transaction_item( "kept" );
  const item_id forgotten = transaction_item( "forgotten" );
  answers.record( forgotten, node_id( 1 ), start );
  answers.record( kept, node_id( 1 ), start + fc::seconds( 1 ) );
  BOOST_CHECK_EQUAL( answers.take( kept, start + lifetime ).size(), 1u );
  answers.record( kept, node_id( 2 ), start + fc::seconds( 1 ) );
  BOOST_CHECK( answers.take( forgotten, start + lifetime + fc::microseconds( 1 ) ).empty() );
  BOOST_CHECK( answers.take( kept, start + fc::seconds( 1 ) + lifetime + fc::microseconds( 1 ) ).empty() );
  BOOST_CHECK_EQUAL( answers.size(), 0u );
}

/// At GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS answers the oldest is forgotten for the next one
BOOST_AUTO_TEST_CASE( unavailable_answers_bounded )
{
  unavailable_answers answers;
  for( uint32_t i = 0; i < GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS; ++i )
    answers.record( transaction_item( "answer " + std::to_string( i ) ), node_id( 1 ), start );
  BOOST_CHECK_EQUAL( answers.size(), size_t( GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS ) );
  answers.record( transaction_item( "one more" ), node_id( 1 ), start );
  BOOST_CHECK_EQUAL( answers.size(), size_t( GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS ) );
  BOOST_CHECK( answers.take( transaction_item( "answer 0" ), start ).empty() );
  BOOST_CHECK_EQUAL( answers.take( transaction_item( "answer 1" ), start ).size(), 1u );
  BOOST_CHECK_EQUAL( answers.take( transaction_item( "one more" ), start ).size(), 1u );
}

/// A peer that answers busy is busy from the request it answered busy for until it delivers a transaction; busy for
/// more than half of a window, it is mostly busy. Time it held requests before answering busy counts, also when it
/// delivered one of them first; time already counted doesn't count twice, and a new window starts afresh
BOOST_AUTO_TEST_CASE( transaction_busy_time_counts_from_the_held_request )
{
  const auto at = [&]( double seconds ) { return start + fc::microseconds( int64_t( seconds * 1000000 ) ); };
  const double window = GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC;

  // brief busy spells, each ended by a delivery 2 s after the request: a fifth of the time
  transaction_busy_time honest;
  for( double t = 0; t + 10 < window; t += 10 )
  {
    honest.record_busy( at( t ), at( t + 0.1 ) );
    honest.record_delivery( at( t + 2 ) );
    BOOST_CHECK( !honest.mostly_busy( at( t + 2 ) ) );
  }

  // requests held 0.6 of the window before the busy answer, then one delivery: mostly busy at the answer
  transaction_busy_time holder;
  holder.record_busy( at( 0 ), at( 0.6 * window ) );
  BOOST_CHECK( holder.mostly_busy( at( 0.6 * window ) ) );
  holder.record_delivery( at( 0.6 * window ) );
  BOOST_CHECK( holder.mostly_busy( at( 0.6 * window ) ) );
  // a request made before that busy spell ended counts only from its end
  holder.record_busy( at( 0.5 * window ), at( 0.7 * window ) );
  holder.record_delivery( at( 0.7 * window ) );
  BOOST_CHECK( holder.mostly_busy( at( 0.7 * window ) ) );
  // the next window starts afresh
  BOOST_CHECK( !holder.mostly_busy( at( window + 1 ) ) );

  // a peer that delivers one of the requests it held before answering busy for the rest is busy from the request
  transaction_busy_time delivering_first;
  delivering_first.record_delivery( at( 0.6 * window ) );
  delivering_first.record_busy( at( 0 ), at( 0.6 * window ) );
  BOOST_CHECK( delivering_first.mostly_busy( at( 0.6 * window ) ) );

  // spells of 0.2 of the window add up: mostly busy at the third
  transaction_busy_time repeated;
  for( int i = 0; i < 3; ++i )
  {
    const double requested = 0.25 * window * i;
    repeated.record_busy( at( requested ), at( requested + 0.2 * window ) );
    BOOST_CHECK_EQUAL( repeated.mostly_busy( at( requested + 0.2 * window ) ), i == 2 );
    repeated.record_delivery( at( requested + 0.2 * window ) );
  }
}

/// A peer kept despite a body mismatch is deprioritized until it delivers a block we accept.
BOOST_AUTO_TEST_CASE( deprioritization_ends_when_peer_delivers_good_block )
{
  auto peer = peer_connection::make_shared( nullptr );
  BOOST_CHECK( !peer->is_block_fetching_deprioritized() );

  peer->deprioritize_block_fetching();
  BOOST_CHECK( peer->is_block_fetching_deprioritized() );

  peer->restore_block_fetching_priority();
  BOOST_CHECK( !peer->is_block_fetching_deprioritized() );
}

/// Without a good block from the peer, the deprioritization lasts for the breaker's window and then lapses.
BOOST_AUTO_TEST_CASE( deprioritization_lapses_after_breaker_window )
{
  auto peer = peer_connection::make_shared( nullptr );
  const fc::time_point before = fc::time_point::now();
  peer->deprioritize_block_fetching();
  const fc::time_point after = fc::time_point::now();

  const fc::microseconds window = fc::seconds( GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC );
  BOOST_CHECK( peer->block_fetching_deprioritized_until >= before + window );
  BOOST_CHECK( peer->block_fetching_deprioritized_until <= after + window );

  peer->block_fetching_deprioritized_until = fc::time_point::now() - fc::microseconds( 1 );
  BOOST_CHECK( !peer->is_block_fetching_deprioritized() );
}

BOOST_AUTO_TEST_SUITE_END()
