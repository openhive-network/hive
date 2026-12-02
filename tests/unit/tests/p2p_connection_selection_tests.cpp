#include <boost/test/unit_test.hpp>

#include <graphene/net/config.hpp>
#include <graphene/net/node.hpp>

#include <algorithm>
#include <string>
#include <vector>

using graphene::net::accepts_exchanged_address;
using graphene::net::accepts_inbound_hello_over_host_limit;
using graphene::net::address_subnet;
using graphene::net::connection_candidate;
using graphene::net::connection_host_of;
using graphene::net::connection_network_group_of;
using graphene::net::exceeds_connections_per_group;
using graphene::net::connection_selection_limits;
using graphene::net::exceeds_connections_per_host;
using graphene::net::exceeds_handshaking_connections_per_host;
using graphene::net::get_connection_spread;
using graphene::net::get_maximum_connections_per_group;
using graphene::net::get_relaxed_connections_per_group;
using graphene::net::get_relaxed_connections_per_host;
using graphene::net::handshaking_inbound_connection;
using graphene::net::host_limited_connection;
using graphene::net::inbound_connections_share_host;
using graphene::net::is_in_any_subnet;
using graphene::net::local_endpoint_in_use_holds;
using graphene::net::select_connection_candidates;
using graphene::net::select_connection_over_host_limit;
using graphene::net::select_handshaking_connection_to_close;

namespace
{
  fc::ip::address address( const std::string& text )
  {
    return fc::ip::address( fc::string( text ) );
  }

  fc::ip::endpoint endpoint( const std::string& text, uint16_t port )
  {
    return fc::ip::endpoint( address( text ), port );
  }

  /// Single-host candidates of one family, `count` of them, each on a host of its own
  std::vector< connection_candidate > single_hosts( bool ipv6, int count, int first = 1 )
  {
    std::vector< connection_candidate > candidates;
    for( int i = first; i < first + count; ++i )
      candidates.push_back( { ipv6 ? endpoint( "2001:db8:" + std::to_string( i ) + "::1", 2001 )
                                   : endpoint( "198.51.100." + std::to_string( i ), 2001 ) } );
    return candidates;
  }

  connection_selection_limits limits( uint32_t free_slots, uint32_t per_host, uint32_t reserved_percent, uint32_t desired = 20 )
  {
    connection_selection_limits result;
    result.free_slots = free_slots;
    result.desired_connections = desired;
    result.maximum_connections_per_host = per_host;
    result.reserved_address_family_percent = reserved_percent;
    return result;
  }

  connection_selection_limits relaxed_limits( uint32_t free_slots, uint32_t per_host, uint32_t desired = 20 )
  {
    connection_selection_limits result = limits( free_slots, per_host, 25, desired );
    result.relax_connections_per_host = true;
    return result;
  }

  /// `count` candidates on the one IPv4 host `host`, on ports from 2001
  std::vector< connection_candidate > ports_on_host( const std::string& host, int count )
  {
    std::vector< connection_candidate > candidates;
    for( int i = 0; i < count; ++i )
      candidates.push_back( { endpoint( host, 2001 + i ) } );
    return candidates;
  }

  size_t count_on_host( const std::vector< fc::ip::endpoint >& selected, const fc::ip::address& host )
  {
    return std::count_if( selected.begin(), selected.end(),
                          [&]( const fc::ip::endpoint& e ) { return connection_host_of( e.get_address() ) == host; } );
  }

  size_t count_ipv4( const std::vector< fc::ip::endpoint >& selected )
  {
    return std::count_if( selected.begin(), selected.end(), []( const fc::ip::endpoint& e ) { return e.get_address().is_ipv4(); } );
  }

  std::vector< fc::ip::address > addresses_of( const std::vector< fc::ip::endpoint >& endpoints )
  {
    std::vector< fc::ip::address > result;
    for( const fc::ip::endpoint& e : endpoints )
      result.push_back( e.get_address() );
    return result;
  }

  /// select_connection_candidates() with @p held_outbound outbound connections held, none of them exempt
  std::vector< fc::ip::endpoint > pick( const std::vector< connection_candidate >& candidates,
                                          const std::vector< fc::ip::address >& held_outbound,
                                          const connection_selection_limits& limits )
  {
    std::vector< host_limited_connection > held;
    for( const fc::ip::address& address : held_outbound )
      held.push_back( { address, false, true } );
    return select_connection_candidates( candidates, held, limits );
  }

  connection_selection_limits group_limits( uint32_t free_slots, uint32_t per_host = 2, uint32_t reserved_percent = 25 )
  {
    connection_selection_limits result = limits( free_slots, per_host, reserved_percent );
    result.outbound_connections_per_group = 2;
    return result;
  }

  size_t count_in_group( const std::vector< fc::ip::endpoint >& selected, const fc::ip::address& group )
  {
    return std::count_if( selected.begin(), selected.end(),
                          [&]( const fc::ip::endpoint& e ) { return connection_network_group_of( e.get_address() ) == group; } );
  }
}

BOOST_AUTO_TEST_SUITE( p2p_connection_selection_tests )

/// An IPv4 address is a host of its own; IPv6 addresses group by their /48, and an IPv4-mapped one is its IPv4 address
BOOST_AUTO_TEST_CASE( hosts_are_ipv4_addresses_and_ipv6_prefixes )
{
  BOOST_CHECK( connection_host_of( address( "51.161.87.109" ) ) == address( "51.161.87.109" ) );
  BOOST_CHECK( connection_host_of( address( "51.161.87.109" ) ) != connection_host_of( address( "51.161.87.110" ) ) );
  BOOST_CHECK( connection_host_of( address( "2a01:4f8:172:2b8f::2" ) ) == connection_host_of( address( "2a01:4f8:172:2b8f:1:2:3:4" ) ) );
  BOOST_CHECK( connection_host_of( address( "2a01:4f8:172:2b8f::2" ) ) == address( "2a01:4f8:172::" ) );
  BOOST_CHECK( connection_host_of( address( "2a01:4f8:172:2b8f::2" ) ) == connection_host_of( address( "2a01:4f8:172:2b90::2" ) ) );
  BOOST_CHECK( connection_host_of( address( "2a01:4f8:172:2b8f::2" ) ) != connection_host_of( address( "2a01:4f8:173:2b8f::2" ) ) );
  BOOST_CHECK( connection_host_of( address( "::ffff:51.161.87.109" ) ) == address( "51.161.87.109" ) );
  BOOST_CHECK( connection_host_of( address( "::1" ) ) == address( "::1" ) );
}

/// Every machine on a link has an address in fe80::/64, so a link-local address is a host of its own
BOOST_AUTO_TEST_CASE( link_local_addresses_are_hosts_of_their_own )
{
  BOOST_CHECK( connection_host_of( address( "fe80::1c2d:3eff:fe4f:5a6b" ) ) == address( "fe80::1c2d:3eff:fe4f:5a6b" ) );
  BOOST_CHECK( connection_host_of( address( "fe80::1c2d:3eff:fe4f:5a6b" ) ) != connection_host_of( address( "fe80::1c2d:3eff:fe4f:5a6c" ) ) );
  BOOST_CHECK( connection_host_of( address( "febf::1" ) ) == address( "febf::1" ) );
  BOOST_CHECK( connection_host_of( address( "fec0::1" ) ) == address( "fec0::" ) );

  const std::vector< fc::ip::address > two_neighbours = { address( "fe80::1" ), address( "fe80::2" ) };
  BOOST_CHECK( !exceeds_connections_per_host( address( "fe80::3" ), two_neighbours, 2 ) );
  BOOST_CHECK( exceeds_connections_per_host( address( "fe80::2" ), two_neighbours, 1 ) );
}

/// The limit counts connections to the host, not to the address; a limit of 0 is never exceeded
BOOST_AUTO_TEST_CASE( per_host_limit )
{
  const fc::ip::address host_a = address( "2a01:4f8:172:2b8f::2" );
  const std::vector< fc::ip::address > one_held = { address( "2a01:4f8:172:2b8f::3" ), address( "23.145.40.230" ) };
  const std::vector< fc::ip::address > two_held = { address( "2a01:4f8:172:2b8f::3" ), address( "2a01:4f8:172:2b8f::2" ) };

  BOOST_CHECK( !exceeds_connections_per_host( host_a, one_held, 2 ) );
  BOOST_CHECK( exceeds_connections_per_host( host_a, two_held, 2 ) );
  BOOST_CHECK( !exceeds_connections_per_host( host_a, two_held, 3 ) );
  BOOST_CHECK( !exceeds_connections_per_host( host_a, two_held, 0 ) );
  BOOST_CHECK( !exceeds_connections_per_host( address( "2a01:4f8:173:2b8f::2" ), two_held, 2 ) );

  BOOST_CHECK( exceeds_connections_per_host( address( "::ffff:23.145.40.230" ), { address( "23.145.40.230" ) }, 1 ) );
}

/// Exempt subnets: one address, a prefix of either family, an IPv4-mapped address matched as IPv4
BOOST_AUTO_TEST_CASE( exempt_subnets )
{
  const address_subnet proxy = address_subnet::from_string( "172.17.0.1" );
  BOOST_CHECK_EQUAL( proxy.prefix_length, 32u );
  BOOST_CHECK( proxy.contains( address( "172.17.0.1" ) ) );
  BOOST_CHECK( proxy.contains( address( "::ffff:172.17.0.1" ) ) );
  BOOST_CHECK( !proxy.contains( address( "172.17.0.2" ) ) );

  const address_subnet private_block = address_subnet::from_string( "10.0.0.0/8" );
  BOOST_CHECK( private_block.contains( address( "10.255.1.2" ) ) );
  BOOST_CHECK( !private_block.contains( address( "11.0.0.1" ) ) );
  BOOST_CHECK( !private_block.contains( address( "::a00:1" ) ) );

  const address_subnet odd_prefix = address_subnet::from_string( "2001:db8:8000::/33" );
  BOOST_CHECK( odd_prefix.contains( address( "2001:db8:ffff::1" ) ) );
  BOOST_CHECK( !odd_prefix.contains( address( "2001:db8:7fff::1" ) ) );
  BOOST_CHECK( !odd_prefix.contains( address( "10.0.0.1" ) ) );

  BOOST_CHECK( address_subnet::from_string( "0.0.0.0/0" ).contains( address( "198.51.100.7" ) ) );
  BOOST_CHECK( address_subnet::from_string( "::/0" ).contains( address( "2a01:4f8::1" ) ) );

  BOOST_CHECK_THROW( address_subnet::from_string( "10.0.0.0/33" ), fc::exception );
  BOOST_CHECK_THROW( address_subnet::from_string( "2001:db8::/129" ), fc::exception );
  BOOST_CHECK_THROW( address_subnet::from_string( "10.0.0.0/" ), fc::exception );
  BOOST_CHECK_THROW( address_subnet::from_string( "10.0.0.0/8x" ), fc::exception );
  BOOST_CHECK_THROW( address_subnet::from_string( "docker-proxy" ), fc::exception );
}

/// Local test networks run many nodes on loopback, which the default exempt list covers
BOOST_AUTO_TEST_CASE( loopback_exempt_by_default )
{
  std::vector< address_subnet > defaults;
  for( const std::string& subnet : graphene::net::node_configuration().host_limit_exempt_subnets )
    defaults.push_back( address_subnet::from_string( subnet ) );
  BOOST_CHECK( is_in_any_subnet( address( "127.0.0.1" ), defaults ) );
  BOOST_CHECK( is_in_any_subnet( address( "127.1.2.3" ), defaults ) );
  BOOST_CHECK( is_in_any_subnet( address( "::1" ), defaults ) );
  BOOST_CHECK( !is_in_any_subnet( address( "10.0.0.1" ), defaults ) );
  BOOST_CHECK( !is_in_any_subnet( address( "::2" ), defaults ) );
}

/// The shared-host warning: counting the refused hello, more than half of the inbound connections are on its host
BOOST_AUTO_TEST_CASE( inbound_connections_on_one_host )
{
  const fc::ip::address proxy = address( "172.17.0.1" );
  BOOST_CHECK( inbound_connections_share_host( proxy, {} ) );
  BOOST_CHECK( inbound_connections_share_host( proxy, { proxy, proxy } ) );
  BOOST_CHECK( inbound_connections_share_host( proxy, { proxy, proxy, address( "198.51.100.1" ) } ) );
  BOOST_CHECK( inbound_connections_share_host( proxy, { proxy, proxy, address( "198.51.100.1" ), address( "198.51.100.2" ) } ) );
  BOOST_CHECK( !inbound_connections_share_host( proxy, { proxy, proxy, address( "198.51.100.1" ), address( "198.51.100.2" ),
                                                         address( "198.51.100.3" ) } ) );
  BOOST_CHECK( !inbound_connections_share_host( proxy, { proxy, address( "198.51.100.1" ), address( "198.51.100.2" ),
                                                         address( "198.51.100.3" ) } ) );
  BOOST_CHECK( inbound_connections_share_host( address( "2a01:4f8:172:2b8f::9" ),
                                               { address( "2a01:4f8:172:2b8f::2" ), address( "2a01:4f8:172:2b8f::3" ), proxy } ) );
}

/// One host offering 7 ports, ahead of 13 single-port hosts in the database: at most 2 of its ports are dialed,
/// and the other slots go to the other hosts
BOOST_AUTO_TEST_CASE( one_host_with_many_ports )
{
  const fc::ip::address crowded = connection_host_of( address( "2a01:4f8:172:2b8f::2" ) );
  std::vector< connection_candidate > candidates;
  for( uint16_t port : { 2154, 2188, 2193, 2291, 2425, 2520, 2543 } )
    candidates.push_back( { endpoint( "2a01:4f8:172:2b8f::2", port ) } );
  const std::vector< connection_candidate > others = single_hosts( true, 13 );
  candidates.insert( candidates.end(), others.begin(), others.end() );

  const std::vector< fc::ip::endpoint > selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, crowded ), 2u );
  BOOST_CHECK_EQUAL( selected.size(), 15u );
  for( const connection_candidate& other : others )
    BOOST_CHECK( std::find( selected.begin(), selected.end(), other.endpoint ) != selected.end() );
  BOOST_CHECK_EQUAL( get_connection_spread( addresses_of( selected ) ).hosts, 14u );

  // two connections to the host held already, active or handshaking: none of its ports is dialed
  const std::vector< fc::ip::address > held = { address( "2a01:4f8:172:2b8f::2" ), address( "2a01:4f8:172:2b8f::2" ) };
  BOOST_CHECK_EQUAL( count_on_host( pick( candidates, held, limits( 18, 2, 25 ) ), crowded ), 0u );

  // without a limit, database order decides
  BOOST_CHECK_EQUAL( count_on_host( pick( candidates, {}, limits( 20, 0, 25 ) ), crowded ), 7u );
}

/// A seed or add-node target is dialed whatever its host holds already, and counts against its host for the rest
BOOST_AUTO_TEST_CASE( exempt_candidates_count_against_their_host )
{
  const fc::ip::address seed_host = address( "51.161.87.109" );
  const std::vector< connection_candidate > candidates = {
    { endpoint( "51.161.87.109", 2001 ), true },
    { endpoint( "51.161.87.109", 2002 ) },
    { endpoint( "51.161.87.109", 2003 ) } };

  std::vector< fc::ip::endpoint > selected = pick( candidates, { seed_host, seed_host }, limits( 10, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 1u );
  BOOST_CHECK( selected[ 0 ] == candidates[ 0 ].endpoint );

  selected = pick( candidates, { seed_host }, limits( 10, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 1u );
  BOOST_CHECK( selected[ 0 ] == candidates[ 0 ].endpoint );

  BOOST_CHECK_EQUAL( pick( candidates, {}, limits( 10, 2, 25 ) ).size(), 2u );
}

/// A full reconnect with candidates of both families, IPv6 ones first in the database: IPv4 keeps its reserved share
/// (25 % of 20) rather than being left out once IPv6 fills the slots
BOOST_AUTO_TEST_CASE( dual_stack_reconnect_keeps_both_families )
{
  std::vector< connection_candidate > candidates = single_hosts( true, 30 );
  const std::vector< connection_candidate > ipv4 = single_hosts( false, 30 );
  candidates.insert( candidates.end(), ipv4.begin(), ipv4.end() );

  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 5u );
  BOOST_CHECK( selected[ 0 ].get_address().is_ipv6() );

  // without a reserved share, database order leaves IPv4 out
  BOOST_CHECK_EQUAL( count_ipv4( pick( candidates, {}, limits( 20, 2, 0 ) ) ), 0u );

  // a share over 50 % is taken as 50 %
  BOOST_CHECK_EQUAL( count_ipv4( pick( candidates, {}, limits( 20, 2, 100 ) ) ), 10u );

  // with fewer IPv4 candidates than the share, IPv6 ones take the rest
  const std::vector< connection_candidate > few_ipv4( candidates.begin(), candidates.begin() + 32 );
  selected = pick( few_ipv4, {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 2u );
}

/// The share counts the connections held: one free slot with no IPv4 connection goes to IPv4, and none is
/// added to a family that holds its share already
BOOST_AUTO_TEST_CASE( reserved_share_counts_held_connections )
{
  std::vector< connection_candidate > candidates = single_hosts( true, 30, 100 );
  const std::vector< connection_candidate > ipv4 = single_hosts( false, 30, 100 );
  candidates.insert( candidates.end(), ipv4.begin(), ipv4.end() );

  std::vector< fc::ip::address > nineteen_ipv6;
  for( const connection_candidate& held : single_hosts( true, 19 ) )
    nineteen_ipv6.push_back( held.endpoint.get_address() );
  std::vector< fc::ip::endpoint > selected = pick( candidates, nineteen_ipv6, limits( 1, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 1u );
  BOOST_CHECK( selected[ 0 ].get_address().is_ipv4() );

  std::vector< fc::ip::address > five_ipv4;
  for( const connection_candidate& held : single_hosts( false, 5 ) )
    five_ipv4.push_back( held.endpoint.get_address() );
  selected = pick( candidates, five_ipv4, limits( 15, 2, 25 ) );
  BOOST_CHECK_EQUAL( selected.size(), 15u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 0u );
}

/// IPv6-only candidates fill every slot: a share is kept only for a family that has candidates
BOOST_AUTO_TEST_CASE( single_family_candidates_fill_every_slot )
{
  std::vector< fc::ip::endpoint > selected = pick( single_hosts( true, 30 ), {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 0u );

  selected = pick( single_hosts( false, 30 ), {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 20u );
}

/// Past the reserved shares, the slots go to the candidates of either family in database order: with IPv4 candidates
/// first in the database, IPv4 takes the 15 unreserved slots and IPv6 keeps its share of 5
BOOST_AUTO_TEST_CASE( unreserved_slots_without_family_preference )
{
  std::vector< connection_candidate > candidates = single_hosts( false, 30 );
  const std::vector< connection_candidate > ipv6 = single_hosts( true, 30 );
  candidates.insert( candidates.end(), ipv6.begin(), ipv6.end() );

  const std::vector< fc::ip::endpoint > selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 15u );
}

/// The reserved share counts outbound connections only: 10 inbound IPv4 connections leave IPv4 short of its share of 5,
/// so the one free slot goes to it, though IPv6 candidates come first in the database and IPv6 holds its share in 5
/// outbound connections
BOOST_AUTO_TEST_CASE( reserved_share_ignores_inbound_connections )
{
  std::vector< connection_candidate > candidates = single_hosts( true, 30, 100 );
  const std::vector< connection_candidate > ipv4 = single_hosts( false, 30, 100 );
  candidates.insert( candidates.end(), ipv4.begin(), ipv4.end() );

  std::vector< host_limited_connection > held;
  for( const connection_candidate& outbound : single_hosts( true, 5 ) )
    held.push_back( { outbound.endpoint.get_address(), false, true } );
  for( const connection_candidate& inbound : single_hosts( false, 10 ) )
    held.push_back( { inbound.endpoint.get_address(), false, false } );
  const std::vector< fc::ip::endpoint > selected = select_connection_candidates( candidates, held, limits( 1, 2, 25 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 1u );
  BOOST_CHECK( selected[ 0 ].get_address().is_ipv4() );
}

/// 100 /64s of one /48 are one host: the per-host limit of 2 holds for them, also for connections held already
BOOST_AUTO_TEST_CASE( ipv6_slash_64s_of_one_slash_48_are_one_host )
{
  const fc::ip::address host = address( "2a01:4f8:172::" );
  std::vector< connection_candidate > candidates;
  for( int i = 1; i <= 100; ++i )
    candidates.push_back( { endpoint( "2a01:4f8:172:" + std::to_string( i ) + "::1", 2001 ) } );
  const std::vector< connection_candidate > others = single_hosts( false, 10 );
  candidates.insert( candidates.end(), others.begin(), others.end() );

  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, host ), 2u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 10u );

  BOOST_CHECK( exceeds_connections_per_host( address( "2a01:4f8:172:ffff::1" ),
                                             { address( "2a01:4f8:172:1::1" ), address( "2a01:4f8:172:2::1" ) }, 2 ) );
  selected = pick( candidates, { address( "2a01:4f8:172:1::1" ), address( "2a01:4f8:172:2::1" ) }, limits( 18, 2, 25 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, host ), 0u );
}

/// Handshaking inbound connections are bounded per /64, not per /48: three nodes in different /64s of one /48 dialing at
/// once are all taken on, while a third from one /64 is past the bound; IPv4 addresses and IPv4-mapped ones stay one host
BOOST_AUTO_TEST_CASE( handshaking_connections_bounded_per_slash_64 )
{
  const uint32_t bound = GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST;
  BOOST_REQUIRE_EQUAL( bound, 2u );
  std::vector< fc::ip::address > handshaking;
  for( int i = 1; i <= 3; ++i )
  {
    const fc::ip::address node = address( "2a01:4f8:172:" + std::to_string( i ) + "::1" );
    BOOST_CHECK_MESSAGE( !exceeds_handshaking_connections_per_host( node, handshaking, bound ), std::string( node ) << " was refused" );
    handshaking.push_back( node );
  }
  BOOST_CHECK( !exceeds_handshaking_connections_per_host( address( "2a01:4f8:172:1::2" ), handshaking, bound ) );
  handshaking.push_back( address( "2a01:4f8:172:1::2" ) );
  BOOST_CHECK( exceeds_handshaking_connections_per_host( address( "2a01:4f8:172:1:ffff::3" ), handshaking, bound ) );
  BOOST_CHECK( !exceeds_handshaking_connections_per_host( address( "2a01:4f8:172:4::1" ), handshaking, bound ) );

  const std::vector< fc::ip::address > ipv4 = { address( "198.51.100.1" ), address( "::ffff:198.51.100.1" ) };
  BOOST_CHECK( exceeds_handshaking_connections_per_host( address( "198.51.100.1" ), ipv4, bound ) );
  BOOST_CHECK( !exceeds_handshaking_connections_per_host( address( "198.51.100.2" ), ipv4, bound ) );
}

/// 100 /48s of one /32 are 100 hosts of one network group: while candidates in 10 other groups are available, the
/// group gets 2 of the 20 slots, and so does each other group once those run short; with that group alone, it gets them all
BOOST_AUTO_TEST_CASE( outbound_connections_spread_over_network_groups )
{
  const fc::ip::address crowded = address( "2a01:4f8::" );
  std::vector< connection_candidate > candidates;
  for( int i = 1; i <= 100; ++i )
    candidates.push_back( { endpoint( "2a01:4f8:" + std::to_string( i ) + "::1", 2001 ) } );
  const std::vector< connection_candidate > crowded_only = candidates;
  // one candidate in each of 10 other groups, 5 IPv6 /32s and 5 IPv4 /16s
  for( int i = 1; i <= 5; ++i )
  {
    candidates.push_back( { endpoint( "2001:" + std::to_string( 0xd00 + i ) + "::1", 2001 ) } );
    candidates.push_back( { endpoint( "198." + std::to_string( 50 + i ) + ".100.1", 2001 ) } );
  }

  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, group_limits( 10 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 10u );
  BOOST_CHECK_EQUAL( count_in_group( selected, crowded ), 2u );

  // 12 slots: the 10 others hold their 1 each and the crowded group its 2; the rest go to it, the only group left
  selected = pick( candidates, {}, group_limits( 20 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_in_group( selected, crowded ), 10u );
  BOOST_CHECK_EQUAL( count_ipv4( selected ), 5u );

  // outbound connections held count: with 2 in the group, it waits for the others
  selected = pick( candidates, { address( "2a01:4f8:1000::1" ), address( "2a01:4f8:1001::1" ) }, group_limits( 10 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 10u );
  BOOST_CHECK_EQUAL( count_in_group( selected, crowded ), 0u );

  // inbound and exempt connections held don't
  const std::vector< host_limited_connection > held = { { address( "2a01:4f8:1000::1" ), false, false },
                                                        { address( "2a01:4f8:1001::1" ), true, true } };
  BOOST_CHECK_EQUAL( count_in_group( select_connection_candidates( candidates, held, group_limits( 10 ) ), crowded ), 2u );

  // with the group alone, every slot is filled from it
  selected = pick( crowded_only, {}, group_limits( 20 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );

  // without a group limit, database order decides
  BOOST_CHECK_EQUAL( count_in_group( pick( candidates, {}, limits( 20, 2, 25 ) ), crowded ), 15u );
}

/// Past the group limit, the slots go to the groups holding the fewest outbound connections, one at a time
BOOST_AUTO_TEST_CASE( network_groups_past_the_limit_take_turns )
{
  std::vector< connection_candidate > candidates;
  for( int i = 1; i <= 10; ++i )
    candidates.push_back( { endpoint( "2a01:4f8:" + std::to_string( i ) + "::1", 2001 ) } );
  for( int i = 1; i <= 10; ++i )
    candidates.push_back( { endpoint( "198.51." + std::to_string( i ) + ".1", 2001 ) } );
  const std::vector< fc::ip::endpoint > selected = pick( candidates, { address( "198.51.200.1" ) }, group_limits( 9, 2, 0 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 9u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "2a01:4f8::" ) ), 5u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "198.51.0.0" ) ), 4u );
}

/// Seed and add-node targets, exempt addresses and loopback are outside the group limit, and don't count against it
BOOST_AUTO_TEST_CASE( exempt_candidates_outside_network_group_limit )
{
  std::vector< connection_candidate > candidates;
  for( int i = 1; i <= 3; ++i )
    candidates.push_back( { endpoint( "2a01:4f8:" + std::to_string( i ) + "::1", 2001 ), true } );
  for( int i = 4; i <= 6; ++i )
    candidates.push_back( { endpoint( "2a01:4f8:" + std::to_string( i ) + "::1", 2001 ) } );
  for( int i = 1; i <= 3; ++i )
    candidates.push_back( { endpoint( "2a01:4f9:" + std::to_string( i ) + "::1", 2001 ) } );
  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, group_limits( 7, 2, 0 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 7u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "2a01:4f8::" ) ), 5u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "2a01:4f9::" ) ), 2u );

  candidates.clear();
  for( int i = 1; i <= 5; ++i )
    candidates.push_back( { endpoint( "127.0." + std::to_string( i ) + ".1", 2001 ) } );
  for( int i = 1; i <= 3; ++i )
    candidates.push_back( { endpoint( "198.51." + std::to_string( i ) + ".1", 2001 ) } );
  for( int i = 1; i <= 3; ++i )
    candidates.push_back( { endpoint( "198.52." + std::to_string( i ) + ".1", 2001 ) } );
  selected = pick( candidates, {}, group_limits( 9, 2, 0 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 9u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "127.0.0.0" ) ), 5u );
  BOOST_CHECK_EQUAL( count_in_group( selected, address( "198.51.0.0" ) ), 2u );
}

/// A network group holds a quarter of the maximum connections, rounded up, for inbound hellos to be accepted: 50 of the
/// default 200.  100 /48s of one /32 reach it after 50 and are refused; other groups and the other family still get in
BOOST_AUTO_TEST_CASE( inbound_network_group_share )
{
  BOOST_CHECK_EQUAL( get_maximum_connections_per_group( 200 ), 50u );
  BOOST_CHECK_EQUAL( get_maximum_connections_per_group( 20 ), 5u );
  BOOST_CHECK_EQUAL( get_maximum_connections_per_group( 6 ), 2u );
  BOOST_CHECK_EQUAL( get_maximum_connections_per_group( 0 ), 0u );

  const uint32_t share = get_maximum_connections_per_group( 200 );
  std::vector< fc::ip::address > accepted;
  for( int i = 1; i <= 100 && !exceeds_connections_per_group( address( "2a01:4f8:" + std::to_string( i ) + "::1" ), accepted, share ); ++i )
    accepted.push_back( address( "2a01:4f8:" + std::to_string( i ) + "::1" ) );
  BOOST_CHECK_EQUAL( accepted.size(), 50u );
  BOOST_CHECK( exceeds_connections_per_group( address( "2a01:4f8:ffff::1" ), accepted, share ) );
  BOOST_CHECK( !exceeds_connections_per_group( address( "2a01:4f9::1" ), accepted, share ) );
  BOOST_CHECK( !exceeds_connections_per_group( address( "198.51.100.1" ), accepted, share ) );
  BOOST_CHECK( !exceeds_connections_per_group( address( "2a01:4f8:ffff::1" ), accepted, 0 ) );
}

/// A node with p2p-max-connections=10 whose connections and candidates are all in one /16 (a private network) lets
/// that group take inbound connections up to its maximum, not only its share of 3; with two groups each may take 5,
/// and from four groups on, enough to fill the slots under it, the share of 3 holds
BOOST_AUTO_TEST_CASE( inbound_network_group_share_gives_way_to_few_groups )
{
  const uint32_t maximum = 10;
  const uint32_t share = get_maximum_connections_per_group( maximum );
  BOOST_REQUIRE_EQUAL( share, 3u );

  std::vector< fc::ip::address > private_network;
  for( int i = 1; i <= 30; ++i )
    private_network.push_back( address( "10.1.0." + std::to_string( i ) ) );
  const uint32_t relaxed = get_relaxed_connections_per_group( private_network, maximum );
  BOOST_CHECK_EQUAL( relaxed, maximum );
  std::vector< fc::ip::address > inbound;
  for( const fc::ip::address& peer : private_network )
    if( !exceeds_connections_per_group( peer, inbound, relaxed ) )
      inbound.push_back( peer );
  BOOST_CHECK_EQUAL( inbound.size(), size_t( maximum ) );

  std::vector< fc::ip::address > two_groups = private_network;
  two_groups.push_back( address( "10.2.0.1" ) );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( two_groups, maximum ), 5u );

  std::vector< fc::ip::address > three_groups = two_groups;
  three_groups.push_back( address( "192.168.0.1" ) );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( three_groups, maximum ), 4u );

  std::vector< fc::ip::address > four_groups = three_groups;
  four_groups.push_back( address( "2a01:4f8::1" ) );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( four_groups, maximum ), share );
  inbound.clear();
  for( const fc::ip::address& peer : private_network )
    if( !exceeds_connections_per_group( peer, inbound, get_relaxed_connections_per_group( four_groups, maximum ) ) )
      inbound.push_back( peer );
  BOOST_CHECK_EQUAL( inbound.size(), size_t( share ) );

  // at the default 200 connections a share of 50 takes four groups to fill
  std::vector< fc::ip::address > default_groups = { address( "198.51.100.1" ), address( "198.52.100.1" ), address( "198.53.100.1" ) };
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( default_groups, 200 ), 67u );
  default_groups.push_back( address( "198.54.100.1" ) );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( default_groups, 200 ), 50u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_group( default_groups, 0 ), 0u );
}

/// Candidates on 2 hosts only, 10 on each: the default (relaxed) limit fills all 20 slots, 10 per host, while a hard
/// limit of 2 stops at 2 per host
BOOST_AUTO_TEST_CASE( relaxed_limit_fills_slots_from_few_hosts )
{
  std::vector< connection_candidate > candidates = ports_on_host( "198.51.100.1", 10 );
  const std::vector< connection_candidate > second = ports_on_host( "198.51.100.2", 10 );
  candidates.insert( candidates.end(), second.begin(), second.end() );

  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.1" ) ), 10u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.2" ) ), 10u );

  selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( selected.size(), 4u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.1" ) ), 2u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.2" ) ), 2u );

  // relaxed, but nothing to limit with 0
  connection_selection_limits unlimited = relaxed_limits( 20, 0 );
  BOOST_CHECK_EQUAL( pick( candidates, {}, unlimited ).size(), 20u );
}

/// Past the limit, each slot goes to the host holding the fewest connections then, counting the ones held already
BOOST_AUTO_TEST_CASE( relaxed_limit_prefers_hosts_with_fewest_connections )
{
  std::vector< connection_candidate > candidates = ports_on_host( "198.51.100.1", 6 );
  const std::vector< connection_candidate > second = ports_on_host( "198.51.100.2", 6 );
  candidates.insert( candidates.end(), second.begin(), second.end() );
  const std::vector< fc::ip::address > held = { address( "198.51.100.1" ), address( "198.51.100.1" ), address( "198.51.100.1" ),
                                                address( "198.51.100.1" ) };

  // the 2nd host gets its 2 under the limit, then 2 more before the 1st host (holding 4) gets another
  std::vector< fc::ip::endpoint > selected = pick( candidates, held, relaxed_limits( 5, 2 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 5u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.2" ) ), 4u );
  BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100.1" ) ), 1u );
  BOOST_CHECK( connection_host_of( selected.back().get_address() ) == address( "198.51.100.1" ) );

  // fewer candidates than free slots: every one of them is picked, no more
  selected = pick( candidates, held, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( selected.size(), 12u );
}

/// With candidates on many hosts the relaxed limit takes none past it: it gives way only to slots that would stay empty
BOOST_AUTO_TEST_CASE( relaxed_limit_holds_with_many_hosts )
{
  std::vector< connection_candidate > candidates;
  for( int host = 1; host <= 12; ++host )
  {
    const std::vector< connection_candidate > on_host = ports_on_host( "198.51.100." + std::to_string( host ), 5 );
    candidates.insert( candidates.end(), on_host.begin(), on_host.end() );
  }
  const std::vector< fc::ip::endpoint > selected = pick( candidates, {}, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( selected.size(), 20u );
  for( int host = 1; host <= 12; ++host )
    BOOST_CHECK_LE( count_on_host( selected, address( "198.51.100." + std::to_string( host ) ) ), 2u );
}

/// Check B of hive#1170: 5 hosts, 7 candidates on one of them, too few in all for the desired 20.  Relaxed, the crowded
/// host gets its share of 4, not all 7; with enough candidates on the others, only as many steps as fill the slots
BOOST_AUTO_TEST_CASE( relaxed_limit_steps_one_host_at_a_time )
{
  const fc::ip::address crowded = address( "198.51.100.1" );
  std::vector< connection_candidate > candidates = ports_on_host( "198.51.100.1", 7 );
  for( int host = 2; host <= 5; ++host )
  {
    const std::vector< connection_candidate > on_host = ports_on_host( "198.51.100." + std::to_string( host ), 1 );
    candidates.insert( candidates.end(), on_host.begin(), on_host.end() );
  }
  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, crowded ), 4u );
  BOOST_CHECK_EQUAL( selected.size(), 8u );

  // held already: the crowded host's share is reached, so nothing more there
  selected = pick( candidates, { crowded, crowded, crowded, crowded }, relaxed_limits( 16, 2 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, crowded ), 0u );
  BOOST_CHECK_EQUAL( selected.size(), 4u );

  // 4 candidates on each of the 4 other hosts: step 4 fills the 20 slots, 4 on every host
  candidates = ports_on_host( "198.51.100.1", 7 );
  for( int host = 2; host <= 5; ++host )
  {
    const std::vector< connection_candidate > on_host = ports_on_host( "198.51.100." + std::to_string( host ), 4 );
    candidates.insert( candidates.end(), on_host.begin(), on_host.end() );
  }
  selected = pick( candidates, {}, relaxed_limits( 20, 2 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 20u );
  for( int host = 1; host <= 5; ++host )
    BOOST_CHECK_EQUAL( count_on_host( selected, address( "198.51.100." + std::to_string( host ) ) ), 4u );

  // with 7 slots past the 10 under the limit, every host gets its 3rd before any gets a 4th
  selected = pick( candidates, {}, relaxed_limits( 17, 2 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 17u );
  for( int host = 1; host <= 5; ++host )
    BOOST_CHECK_GE( count_on_host( selected, address( "198.51.100." + std::to_string( host ) ) ), 3u );

  // a host already a step further than the others waits for them
  const fc::ip::address other = address( "198.51.100.2" );
  selected = pick( { { endpoint( "198.51.100.1", 3000 ) }, { endpoint( "198.51.100.2", 3000 ) } },
                                           { crowded, crowded, crowded, other, other }, relaxed_limits( 1, 2 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 1u );
  BOOST_CHECK( connection_host_of( selected.front().get_address() ) == other );

  // a hard limit takes none of them past it
  selected = pick( candidates, {}, limits( 20, 2, 25 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, crowded ), 2u );
}

/// The relaxed limit: the lowest step that reaches the desired connections, or each host's share when none does
BOOST_AUTO_TEST_CASE( relaxed_connections_per_host )
{
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 10, 10 }, 2, 20 ), 10u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 1, 5 }, 2, 4 ), 3u );     // the 2-host case: 1 + 3 reach 4
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 15, 5 }, 2, 20 ), 15u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 7, 1, 1, 1, 1 }, 2, 20 ), 4u ); // short anyway: ceil(20 / 5)
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 7, 3, 3, 3, 3 }, 2, 20 ), 4u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 7, 4, 4, 4, 4 }, 2, 20 ), 4u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 7, 7, 7 }, 2, 20 ), 7u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 5, 5, 5, 5, 5, 5, 5, 5, 5, 5 }, 2, 20 ), 2u ); // not relaxed
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 1 }, 2, 1 ), 2u ); // never below the limit
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( {}, 2, 20 ), 2u );
  BOOST_CHECK_EQUAL( get_relaxed_connections_per_host( { 7, 1 }, 0, 20 ), 0u );
}

/// The relaxed steps look at the first GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS candidates the limit left out only:
/// one host offering far more ports than that costs a pass no more, and a candidate past them waits for a later pass
BOOST_AUTO_TEST_CASE( relaxed_limit_scans_a_bounded_number_of_candidates )
{
  const fc::ip::address crowded = address( "198.51.100.1" );
  const fc::ip::address late = address( "198.51.100.2" );
  // the 2 under the limit, then GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS left out on the same host, then one on another
  std::vector< connection_candidate > candidates = ports_on_host( "198.51.100.1", GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS + 2 );
  candidates.push_back( { endpoint( "198.51.100.2", 2001 ) } );
  // the late host has a slot under the limit: it is taken before the relaxed steps, whatever its position
  std::vector< fc::ip::endpoint > selected = pick( candidates, {}, relaxed_limits( 4, 2 ) );
  BOOST_REQUIRE_EQUAL( selected.size(), 4u );
  BOOST_CHECK_EQUAL( count_on_host( selected, late ), 1u );

  // held at the limit, the late host is one of the left out, past the scanned ones: the slots go to the crowded host
  selected = pick( candidates, { late, late }, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, late ), 0u );
  BOOST_CHECK_EQUAL( count_on_host( selected, crowded ), 18u );

  // among the scanned ones it is picked first, holding fewer than the crowded host by then
  std::rotate( candidates.begin() + 2, candidates.end() - 1, candidates.end() );
  selected = pick( candidates, { late, late }, relaxed_limits( 20, 2 ) );
  BOOST_CHECK_EQUAL( count_on_host( selected, late ), 1u );
}

/// Endpoints learned from a peer: public ones from anyone; loopback ones from a peer at a loopback or the unspecified
/// address only (a peer dialed at 0.0.0.0 or :: is on this machine); private and
/// link-local ones from a private or link-local peer only; IPv4-mapped forms of both judged as the IPv4 address
BOOST_AUTO_TEST_CASE( exchanged_addresses )
{
  const auto takes = []( const std::string& text, const fc::ip::address& from )
  {
    return accepts_exchanged_address( fc::ip::endpoint( address( text ), 2001 ), from );
  };
  const fc::ip::address public_peer = address( "198.51.100.1" );
  const fc::ip::address public_ipv6_peer = address( "2001:db8::1" );
  const fc::ip::address loopback_peer = address( "127.0.0.1" );
  const fc::ip::address unspecified_peer = address( "0.0.0.0" );
  const fc::ip::address unspecified_ipv6_peer = address( "::" );
  const fc::ip::address private_peer = address( "10.1.2.3" );
  const fc::ip::address private_ipv6_peer = address( "fd00::1" );

  BOOST_CHECK( takes( "203.0.113.7", public_peer ) );
  BOOST_CHECK( takes( "2001:db8:1::7", private_peer ) );
  BOOST_CHECK( takes( "::ffff:203.0.113.7", public_ipv6_peer ) );

  for( const char* loopback : { "127.0.0.1", "127.0.0.2", "::1", "::ffff:127.0.0.1" } )
  {
    BOOST_CHECK_MESSAGE( !takes( loopback, public_peer ), loopback );
    BOOST_CHECK_MESSAGE( !takes( loopback, public_ipv6_peer ), loopback );
    BOOST_CHECK_MESSAGE( !takes( loopback, private_peer ), loopback );
    BOOST_CHECK_MESSAGE( takes( loopback, loopback_peer ), loopback );
    BOOST_CHECK_MESSAGE( takes( loopback, unspecified_peer ), loopback );
    BOOST_CHECK_MESSAGE( takes( loopback, unspecified_ipv6_peer ), loopback );
    BOOST_CHECK_MESSAGE( takes( loopback, address( "::ffff:0.0.0.0" ) ), loopback );
  }
  for( const char* local : { "10.0.0.5", "172.16.0.5", "192.168.1.5", "169.254.0.5", "fd00::5", "fe80::5", "::ffff:192.168.1.5" } )
  {
    BOOST_CHECK_MESSAGE( !takes( local, public_peer ), local );
    BOOST_CHECK_MESSAGE( takes( local, private_peer ), local );
    BOOST_CHECK_MESSAGE( takes( local, private_ipv6_peer ), local );
    BOOST_CHECK_MESSAGE( !takes( local, loopback_peer ), local );
    BOOST_CHECK_MESSAGE( !takes( local, unspecified_peer ), local );
  }
  // only the unspecified address itself is this machine, not the rest of 0.0.0.0/8
  BOOST_CHECK( !takes( "127.0.0.1", address( "0.1.2.3" ) ) );
  // a peer at an IPv4-mapped address is the IPv4 peer
  BOOST_CHECK( takes( "127.0.0.2", address( "::ffff:127.0.0.1" ) ) );
  BOOST_CHECK( takes( "10.0.0.5", address( "::ffff:10.1.2.3" ) ) );
}

/// Endpoints no peer gives us, whatever its address: port 0, unspecified, multicast, 0.0.0.0/8, 100.64.0.0/10 and
/// 240.0.0.0/4 addresses, IPv4-compatible ones, and translation and tunnel addresses leading to a loopback or private
/// IPv4 address; such addresses leading to a public one are taken
BOOST_AUTO_TEST_CASE( never_exchanged_endpoints )
{
  const std::vector< fc::ip::address > peers = { address( "198.51.100.1" ), address( "2001:db8::1" ), address( "127.0.0.1" ),
                                                 address( "::1" ), address( "10.1.2.3" ), address( "fd00::1" ) };
  for( const fc::ip::address& peer : peers )
  {
    BOOST_TEST_CONTEXT( "from " << std::string( peer ) )
    {
      BOOST_CHECK( !accepts_exchanged_address( fc::ip::endpoint( address( "203.0.113.7" ), 0 ), peer ) );
      BOOST_CHECK( !accepts_exchanged_address( fc::ip::endpoint( address( "127.0.0.1" ), 0 ), peer ) );
      for( const char* never : { "0.0.0.0", "::", "::ffff:0.0.0.0", "0.1.2.3", "224.0.0.1", "239.255.255.250", "ff02::1",
                                 "::ffff:224.0.0.1", "100.64.0.1", "100.127.255.254", "::ffff:100.64.0.1", "240.0.0.1",
                                 "255.255.255.255", "::7f00:1", "::a00:5", "::cb00:7107",
                                 "64:ff9b::7f00:1", "64:ff9b::c0a8:105", "64:ff9b:1::a00:5", "2002:7f00:1::1", "2002:c0a8:105::1",
                                 "2002:6440:1::1", "2001:0:cb00:7107::80ff:fefe", "2001:0:c0a8:105::34ff:8efa",
                                 "2001:db8::5efe:7f00:1", "fe80::200:5efe:c0a8:105" } )
        BOOST_CHECK_MESSAGE( !accepts_exchanged_address( fc::ip::endpoint( address( never ), 2001 ), peer ), never );
    }
  }
  const fc::ip::address public_peer = address( "198.51.100.1" );
  for( const char* tunneled : { "64:ff9b::cb00:7107", "64:ff9b:1::cb00:7107", "2002:cb00:7107::1", "2001:0:cb00:7107::34ff:8ef8",
                                "2001:db8::5efe:cb00:7107" } )
    BOOST_CHECK_MESSAGE( accepts_exchanged_address( fc::ip::endpoint( address( tunneled ), 2001 ), public_peer ), tunneled );
}

/// The connection that gives way to a new host: not exempt, on the host with the most connections over the limit,
/// the last one of that host; none when nothing is over the limit or there is no limit
BOOST_AUTO_TEST_CASE( connection_over_host_limit )
{
  const fc::ip::address a = address( "198.51.100.1" );
  const fc::ip::address b = address( "198.51.100.2" );
  const fc::ip::address c = address( "198.51.100.3" );

  BOOST_CHECK( !select_connection_over_host_limit( { { a }, { a }, { b }, { b }, { c } }, 2 ) );
  BOOST_CHECK( !select_connection_over_host_limit( { { a }, { a }, { a } }, 0 ) );

  fc::optional< size_t > selected = select_connection_over_host_limit( { { a }, { b }, { a }, { b }, { b }, { a }, { b }, { c } }, 2 );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 6u ); // b holds 4, a 3: the last of b

  // equal hosts: the first one over the limit, its last connection
  selected = select_connection_over_host_limit( { { a }, { b }, { a }, { b }, { b }, { a } }, 2 );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 5u );

  // an exempt connection counts against its host, but is never the one closed
  selected = select_connection_over_host_limit( { { a }, { a }, { a, true } }, 2 );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 1u );
  BOOST_CHECK( !select_connection_over_host_limit( { { a, true }, { a, true }, { a, true } }, 2 ) );

  // an IPv6 host is its /64
  selected = select_connection_over_host_limit( { { address( "2001:db8::1" ) }, { address( "2001:db8::2" ) }, { address( "2001:db8::3" ) } }, 2 );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 2u );
}

/// The connection log line's spread: distinct hosts, and connections per family (an IPv4-mapped address is IPv4)
BOOST_AUTO_TEST_CASE( spread_of_connections )
{
  const graphene::net::connection_spread spread = get_connection_spread( {
    address( "2a01:4f8:172:2b8f::2" ), address( "2a01:4f8:172:2b8f::3" ), address( "2607:5300:203:c38d::" ),
    address( "51.161.87.109" ), address( "::ffff:51.161.87.109" ), address( "23.145.40.230" ) } );
  BOOST_CHECK_EQUAL( spread.hosts, 4u );
  BOOST_CHECK_EQUAL( spread.ipv6, 3u );
  BOOST_CHECK_EQUAL( spread.ipv4, 3u );
}

/// A hello from a peer that dialed us, over the relaxed default limit: taken while we hold fewer than the desired
/// connections and its host, counting the hello, holds no more than its share of them, ceil(desired / hosts), nor
/// more than half of them
BOOST_AUTO_TEST_CASE( inbound_hello_over_relaxed_limit )
{
  const fc::ip::address a = address( "10.0.0.1" );
  const fc::ip::address b = address( "10.0.0.2" );
  const fc::ip::address c = address( "10.0.0.3" );

  // one host only: its share is all 8, so the third and the fourth are taken, the fifth is over half
  BOOST_CHECK( accepts_inbound_hello_over_host_limit( a, { a, a }, 8 ) );
  BOOST_CHECK( accepts_inbound_hello_over_host_limit( a, { a, a, a }, 8 ) );
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( a, { a, a, a, a }, 8 ) );

  // desired met: refused, whatever the host holds
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( a, { a, a, a, b, b, b, b, b }, 8 ) );
  BOOST_CHECK( accepts_inbound_hello_over_host_limit( a, { a, a, a, b, b, b, b }, 8 ) );

  // three hosts: a share of ceil(8 / 3) = 3, so a host with 2 gets a third, one with 3 no fourth
  BOOST_CHECK( accepts_inbound_hello_over_host_limit( a, { a, a, b, c }, 8 ) );
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( a, { a, a, a, b, c }, 8 ) );
  // four hosts: a share of 2, which the third from a host exceeds
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( a, { a, a, b, c, address( "10.0.0.4" ) }, 8 ) );

  // a node desiring 3 takes at most 1 from a host past the limit, so never a third
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( a, { a, a }, 3 ) );

  // a host is its IPv6 /64
  BOOST_CHECK( accepts_inbound_hello_over_host_limit( address( "2001:db8::3" ), { address( "2001:db8::1" ), address( "2001:db8::2" ) }, 8 ) );
  BOOST_CHECK( !accepts_inbound_hello_over_host_limit( address( "2001:db8::5" ),
    { address( "2001:db8::1" ), address( "2001:db8::2" ), address( "2001:db8::3" ), address( "2001:db8::4" ) }, 8 ) );
}

/// A network group is the /16 of an IPv4 address (of the IPv4 address an IPv4-mapped one maps) and the /32 of an IPv6 one
BOOST_AUTO_TEST_CASE( network_groups )
{
  BOOST_CHECK( connection_network_group_of( address( "198.51.100.1" ) ) == address( "198.51.0.0" ) );
  BOOST_CHECK( connection_network_group_of( address( "198.51.7.200" ) ) == connection_network_group_of( address( "198.51.100.1" ) ) );
  BOOST_CHECK( connection_network_group_of( address( "198.52.100.1" ) ) != connection_network_group_of( address( "198.51.100.1" ) ) );
  BOOST_CHECK( connection_network_group_of( address( "::ffff:198.51.100.1" ) ) == address( "198.51.0.0" ) );
  BOOST_CHECK( connection_network_group_of( address( "2001:db8:1:2::1" ) ) == address( "2001:db8::" ) );
  BOOST_CHECK( connection_network_group_of( address( "2001:db8:ffff:1::1" ) ) == connection_network_group_of( address( "2001:db8:1:2::1" ) ) );
  BOOST_CHECK( connection_network_group_of( address( "2001:db9::1" ) ) != connection_network_group_of( address( "2001:db8::1" ) ) );
}

/// The handshaking connection that gives way to a new one: of those that sent no hello, the oldest of the network
/// group with the most of them; none when all of them sent their hello
BOOST_AUTO_TEST_CASE( handshaking_connection_to_close )
{
  const fc::time_point t = fc::time_point::from_iso_string( "2026-11-22T00:00:00" );
  const auto at = [&]( int seconds ) { return t + fc::seconds( seconds ); };

  BOOST_CHECK( !select_handshaking_connection_to_close( {} ) );
  BOOST_CHECK( !select_handshaking_connection_to_close( { { address( "198.51.100.1" ), at( 0 ), true },
                                                          { address( "203.0.113.1" ), at( 1 ), true } } ) );

  // a hello counts, however old the connection: the oldest of those without one goes
  fc::optional< size_t > selected = select_handshaking_connection_to_close( { { address( "198.51.100.1" ), at( 0 ), true },
                                                                             { address( "198.51.100.2" ), at( 3 ) },
                                                                             { address( "198.51.100.3" ), at( 2 ) } } );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 2u );

  // the group holding the most goes first, though another holds an older one; IPv4 groups are /16s
  selected = select_handshaking_connection_to_close( { { address( "203.0.113.1" ), at( 0 ) },
                                                       { address( "198.51.1.1" ), at( 5 ) },
                                                       { address( "198.51.2.1" ), at( 4 ) },
                                                       { address( "198.51.3.1" ), at( 6 ) } } );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 2u );

  // connections with a hello don't count toward their group
  selected = select_handshaking_connection_to_close( { { address( "203.0.113.1" ), at( 1 ) },
                                                       { address( "203.0.113.2" ), at( 2 ) },
                                                       { address( "198.51.1.1" ), at( 0 ), true },
                                                       { address( "198.51.2.1" ), at( 0 ), true },
                                                       { address( "198.51.3.1" ), at( 0 ), true },
                                                       { address( "198.51.4.1" ), at( 3 ) } } );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 0u );

  // groups holding as many: the one with the oldest
  selected = select_handshaking_connection_to_close( { { address( "203.0.113.1" ), at( 2 ) },
                                                       { address( "198.51.1.1" ), at( 1 ) } } );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 1u );

  // IPv6 groups are /32s: many hosts of one provider are one group, and an IPv4-mapped address is its IPv4 group
  selected = select_handshaking_connection_to_close( { { address( "2001:db9::1" ), at( 0 ) },
                                                       { address( "2001:db8:1::1" ), at( 3 ) },
                                                       { address( "2001:db8:2::1" ), at( 2 ) },
                                                       { address( "::ffff:198.51.1.1" ), at( 1 ) },
                                                       { address( "198.51.2.1" ), at( 1 ) },
                                                       { address( "2001:db8:3::1" ), at( 4 ) } } );
  BOOST_REQUIRE( selected );
  BOOST_CHECK_EQUAL( *selected, 2u );
}


BOOST_AUTO_TEST_CASE( address_pair_in_use_retried_soon_then_held )
{
  const fc::ip::endpoint peer = endpoint( "127.0.0.1", 2001 );
  const fc::ip::endpoint other = endpoint( "127.0.0.1", 2002 );
  const fc::microseconds short_hold = fc::seconds( GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC );
  const fc::microseconds long_hold = fc::seconds( GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC );
  BOOST_REQUIRE( short_hold < long_hold );
  local_endpoint_in_use_holds holds;
  fc::time_point now = fc::time_point( fc::seconds( 1000000 ) );
  BOOST_CHECK( !holds.is_held( peer, now ) );
  BOOST_CHECK( holds.next_release( now ) == fc::time_point::maximum() );

  // the first failures in a row hold the peer only briefly: it is a candidate again once the short hold ends
  for( uint32_t failure = 1; failure <= GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES; ++failure )
  {
    BOOST_CHECK( holds.record( peer, now ) == short_hold );
    BOOST_CHECK( holds.is_held( peer, now ) );
    BOOST_CHECK( holds.is_held( peer, now + short_hold - fc::milliseconds( 1 ) ) );
    BOOST_CHECK( !holds.is_held( other, now ) );
    BOOST_CHECK( holds.next_release( now ) == now + short_hold );
    now += short_hold;
    holds.expire( now );
    BOOST_CHECK( !holds.is_held( peer, now ) );
    BOOST_CHECK( holds.next_release( now ) == fc::time_point::maximum() );
  }

  // once the short retries found the pair still in use, the peer is held for the long interval, every time
  for( int failure = 0; failure < 2; ++failure )
  {
    BOOST_CHECK( holds.record( peer, now ) == long_hold );
    holds.expire( now + short_hold );
    BOOST_CHECK( holds.is_held( peer, now + short_hold ) );
    BOOST_CHECK( holds.is_held( peer, now + long_hold - fc::milliseconds( 1 ) ) );
    BOOST_CHECK( holds.next_release( now ) == now + long_hold );
    now += long_hold;
    BOOST_CHECK( !holds.is_held( peer, now ) );
  }

  // a dial that connected (or failed otherwise) starts the count over
  holds.forget( peer );
  BOOST_CHECK( holds.record( peer, now ) == short_hold );

  // as does a long quiet spell after the last hold ended
  for( uint32_t failure = 1; failure < GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES; ++failure )
    BOOST_CHECK( holds.record( peer, now ) == short_hold );
  BOOST_CHECK( holds.record( peer, now ) == long_hold );
  holds.expire( now + long_hold + long_hold - fc::milliseconds( 1 ) );
  BOOST_CHECK( holds.record( peer, now ) == long_hold );
  now += long_hold + long_hold;
  holds.expire( now );
  BOOST_CHECK( holds.record( peer, now ) == short_hold );

  // the earliest running hold is the next release
  BOOST_CHECK( holds.record( other, now - fc::seconds( 1 ) ) == short_hold );
  BOOST_CHECK( holds.next_release( now ) == now - fc::seconds( 1 ) + short_hold );
}

BOOST_AUTO_TEST_SUITE_END()
