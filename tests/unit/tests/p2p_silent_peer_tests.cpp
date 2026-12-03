#include <boost/test/unit_test.hpp>

#include <graphene/net/node.hpp>

#include <vector>

using graphene::net::silent_peer_candidate;
using graphene::net::silent_peer_sweep;
using graphene::net::select_silent_peers_to_disconnect;

namespace {

const fc::time_point now = fc::time_point::from_iso_string( "2026-11-21T00:00:00" );

silent_peer_sweep sweep( size_t kept_at_least = 2 )
{
  silent_peer_sweep result;
  result.now = now;
  result.window = fc::seconds( 180 );
  result.kept_at_least = kept_at_least;
  return result;
}

silent_peer_candidate useful_seconds_ago( int64_t seconds, bool exempt = false )
{
  return { now - fc::seconds( seconds ), exempt };
}

} // namespace

BOOST_AUTO_TEST_SUITE( p2p_silent_peer_tests )

/// Peers idle for longer than the window are picked, the longest idle first; a peer just inside it is not
BOOST_AUTO_TEST_CASE( silent_peers_picked_longest_silent_first )
{
  const std::vector< silent_peer_candidate > peers = {
    useful_seconds_ago( 5 ), useful_seconds_ago( 200 ), useful_seconds_ago( 180 ), useful_seconds_ago( 400 ), useful_seconds_ago( 1 ) };
  const std::vector< size_t > picked = select_silent_peers_to_disconnect( peers, sweep() );
  BOOST_CHECK( picked == std::vector< size_t >( { 3, 1 } ) );
}

/// An exempt peer (one taken up for a peer expansion, one we wait for sync blocks from) is never picked however long it was idle
BOOST_AUTO_TEST_CASE( exempt_peers_kept )
{
  const std::vector< silent_peer_candidate > peers = {
    useful_seconds_ago( 1000, true ), useful_seconds_ago( 300 ), useful_seconds_ago( 1 ), useful_seconds_ago( 2 ) };
  BOOST_CHECK( select_silent_peers_to_disconnect( peers, sweep() ) == std::vector< size_t >( { 1 } ) );
}

/// With no floor every idle peer is picked
BOOST_AUTO_TEST_CASE( all_idle_picked_without_a_floor )
{
  const std::vector< silent_peer_candidate > peers = { useful_seconds_ago( 1000 ), useful_seconds_ago( 500 ), useful_seconds_ago( 300 ) };
  BOOST_CHECK( select_silent_peers_to_disconnect( peers, sweep( 0 ) ) == std::vector< size_t >( { 0, 1, 2 } ) );
}

/// The picks leave kept_at_least of all peers, idle or not; the most recently useful idle peers are the ones kept
BOOST_AUTO_TEST_CASE( floor_of_kept_connections )
{
  std::vector< silent_peer_candidate > peers = { useful_seconds_ago( 1 ), useful_seconds_ago( 300 ), useful_seconds_ago( 900 ), useful_seconds_ago( 600 ) };
  BOOST_CHECK( select_silent_peers_to_disconnect( peers, sweep() ) == std::vector< size_t >( { 2, 3 } ) );

  peers = { useful_seconds_ago( 300 ), useful_seconds_ago( 900 ), useful_seconds_ago( 600 ) };
  BOOST_CHECK( select_silent_peers_to_disconnect( peers, sweep() ) == std::vector< size_t >( { 1 } ) );

  peers = { useful_seconds_ago( 300 ), useful_seconds_ago( 900 ) };
  BOOST_CHECK( select_silent_peers_to_disconnect( peers, sweep() ).empty() );
}

/// A window of 0 (silent_peer_disconnect_timeout 0) replaces nobody
BOOST_AUTO_TEST_CASE( zero_window_disables )
{
  silent_peer_sweep disabled = sweep( 0 );
  disabled.window = fc::microseconds();
  BOOST_CHECK( select_silent_peers_to_disconnect( { useful_seconds_ago( 1000 ) }, disabled ).empty() );
}

BOOST_AUTO_TEST_SUITE_END()
