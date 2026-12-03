#include <boost/test/unit_test.hpp>

#include <graphene/net/config.hpp>
#include <graphene/net/core_messages.hpp>
#include <graphene/net/message.hpp>

#include <fc/crypto/sha256.hpp>
#include <fc/io/raw.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace graphene::net;

namespace {

/// the size of the crafted messages: the largest a peer may send before its hello is accepted
const size_t crafted_size = GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE;

/// a generous bound on reading a crafted message 1000 times: the readers look at each byte at most once
const std::chrono::seconds max_reading_time( 5 );

/// user_data as a 1.28.8 or 1.28.9-rc2 node sends it (generate_hello_user_data() of those releases), with
/// the capability keys of this build when @p with_capabilities
fc::mutable_variant_object released_user_data( bool with_capabilities )
{
  const fc::ecc::private_key key = fc::ecc::private_key::regenerate( fc::sha256::hash( "released node" ) );
  fc::mutable_variant_object user_data;
  user_data[ "fc_git_revision_sha" ] = "0123456789abcdef0123456789abcdef01234567";
  user_data[ "fc_git_revision_unix_timestamp" ] = uint32_t( 1763000000 );
  user_data[ "platform" ] = "linux";
  user_data[ "bitness" ] = uint32_t( 64 );
  user_data[ "node_id" ] = node_id_t( key.get_public_key().serialize() );
  user_data[ "last_known_block_hash" ] = item_hash_t::hash( std::string( "head" ) );
  user_data[ "last_known_block_number" ] = uint32_t( 101000000 );
  user_data[ "last_known_block_time" ] = fc::time_point_sec( 1763000000 );
  user_data[ "last_known_fork_block_number" ] = uint32_t( 88000000 );
  user_data[ "chain_id" ] = fc::sha256::hash( std::string( "chain" ) );
  user_data[ "last_available_zstd_compression_dictionary_number" ] = uint8_t( 98 );
  if( with_capabilities )
  {
    user_data[ GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES ] = true;
    user_data[ GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY ] = true;
  }
  return user_data;
}

hello_message make_hello( const fc::variant_object& user_data, const std::string& user_agent = "Hive" )
{
  const fc::ecc::private_key key = fc::ecc::private_key::regenerate( fc::sha256::hash( "released node" ) );
  return hello_message( user_agent, GRAPHENE_NET_PROTOCOL_VERSION, fc::ip::address( "203.0.113.7" ), 2001, 2001,
                        key.get_public_key().serialize(), key.sign_compact( fc::sha256::hash( "secret" ) ), user_data );
}

std::vector< char > pack_hello( const fc::variant_object& user_data, const std::string& user_agent = "Hive" )
{
  return message( make_hello( user_data, user_agent ) ).data;
}

std::vector< char > pack_legacy_hello( const fc::variant_object& user_data, const std::string& user_agent = "Hive" )
{
  const hello_message hello = make_hello( user_data, user_agent );
  return message( legacy_hello_message( hello.user_agent, hello.core_protocol_version, fc::ip::legacy_address( hello.inbound_address ),
                                        hello.inbound_port, hello.outbound_port, hello.node_public_key, hello.signed_shared_secret,
                                        hello.user_data ) ).data;
}

/// a hello of either form whose user_data is @p user_data_bytes as they are, packed by hand
std::vector< char > hello_with_raw_user_data( bool legacy, const std::vector< char >& user_data_bytes )
{
  std::vector< char > payload = legacy ? pack_legacy_hello( fc::variant_object() ) : pack_hello( fc::variant_object() );
  BOOST_REQUIRE_EQUAL( payload.back(), 0 ); // the empty user_data's count
  payload.pop_back();
  payload.insert( payload.end(), user_data_bytes.begin(), user_data_bytes.end() );
  return payload;
}

std::vector< char > packed_unsigned_int( uint32_t value )
{
  return fc::raw::pack_to_vector( fc::unsigned_int( value ) );
}

void append( std::vector< char >& to, const std::vector< char >& bytes )
{
  to.insert( to.end(), bytes.begin(), bytes.end() );
}

/// a variant @p depth objects deep, deeper than fc::raw decodes when over MAX_RECURSION_DEPTH
fc::variant nested_variant( uint32_t depth )
{
  fc::variant v = "bottom";
  for( uint32_t i = 0; i < depth; ++i )
  {
    fc::mutable_variant_object level;
    level[ "nested" ] = v;
    v = fc::variant( level );
  }
  return v;
}

template< typename Read >
void require_bounded_time( const char* what, Read&& read )
{
  const auto began = std::chrono::steady_clock::now();
  for( int i = 0; i < 1000; ++i )
    read();
  const auto elapsed = std::chrono::steady_clock::now() - began;
  BOOST_CHECK_MESSAGE( elapsed < max_reading_time, what << " took "
                       << std::chrono::duration_cast< std::chrono::milliseconds >( elapsed ).count() << " ms" );
}

} // namespace

BOOST_AUTO_TEST_SUITE( p2p_handshake_message_tests )

/// the hellos released nodes and this build send pass in both forms, and decode as before
BOOST_AUTO_TEST_CASE( released_hellos_pass )
{
  for( bool with_capabilities : { false, true } )
    BOOST_TEST_CONTEXT( "capability keys " << with_capabilities )
    {
      const fc::mutable_variant_object user_data = released_user_data( with_capabilities );
      const std::vector< char > hello = pack_hello( user_data, "Hive 1.28.9-rc2" );
      const std::vector< char > legacy = pack_legacy_hello( user_data, "Hive 1.28.9-rc2" );
      BOOST_CHECK_LT( hello.size(), 1024u );
      BOOST_CHECK( find_hello_payload_problem( hello, false ) == nullptr );
      BOOST_CHECK( find_hello_payload_problem( legacy, true ) == nullptr );
      BOOST_CHECK_EQUAL( message( make_hello( user_data ) ).as< hello_message >().user_data.size(), user_data.size() );
    }

  // an IPv6 inbound address and the graphene-era keys
  fc::mutable_variant_object user_data = released_user_data( true );
  user_data[ "graphene_git_revision_sha" ] = "0123456789abcdef0123456789abcdef01234567";
  user_data[ "graphene_git_revision_unix_timestamp" ] = uint32_t( 1500000000 );
  hello_message hello = make_hello( user_data );
  hello.inbound_address = fc::ip::address( "2001:db8::7" );
  BOOST_CHECK( find_hello_payload_problem( message( hello ).data, false ) == nullptr );

  // every scalar type, and the most entries passed
  fc::mutable_variant_object scalars;
  scalars[ "null" ] = fc::variant();
  scalars[ "int" ] = int64_t( -1 );
  scalars[ "uint" ] = uint64_t( 1 );
  scalars[ "double" ] = 1.5;
  scalars[ "bool" ] = false;
  scalars[ "string" ] = "s";
  for( size_t i = scalars.size(); i < GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES; ++i )
    scalars[ "k" + std::to_string( i ) ] = uint32_t( i );
  BOOST_CHECK( find_hello_payload_problem( pack_hello( scalars ), false ) == nullptr );
  BOOST_CHECK( find_hello_payload_problem( pack_legacy_hello( scalars ), true ) == nullptr );
}

/// a hello over the size limit is refused, though it would decode
BOOST_AUTO_TEST_CASE( oversized_hello_refused )
{
  const std::string long_agent( GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE, 'a' );
  const std::vector< char > hello = pack_hello( released_user_data( true ), long_agent );
  const std::vector< char > legacy = pack_legacy_hello( released_user_data( true ), long_agent );
  BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( hello, false ) ), "hello message too large" );
  BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( legacy, true ) ), "hello message too large" );

  const std::string agent_at_limit( GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE - 1024, 'a' );
  BOOST_CHECK( find_hello_payload_problem( pack_hello( released_user_data( true ), agent_at_limit ), false ) == nullptr );
}

/// user_data with more entries than the limit, or with a value that isn't a scalar, is refused in both forms
BOOST_AUTO_TEST_CASE( hello_user_data_shape_refused )
{
  for( bool legacy : { false, true } )
    BOOST_TEST_CONTEXT( "legacy " << legacy )
    {
      const auto problem = [&]( const fc::variant_object& user_data )
      {
        const char* found = find_hello_payload_problem( legacy ? pack_legacy_hello( user_data ) : pack_hello( user_data ), legacy );
        return std::string( found ? found : "" );
      };

      fc::mutable_variant_object too_many;
      for( size_t i = 0; i <= GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES; ++i )
        too_many[ "k" + std::to_string( i ) ] = true;
      BOOST_CHECK_EQUAL( problem( too_many ), "too many user_data entries in hello message" );

      const std::string not_scalar = "user_data value in hello message is not a scalar or is malformed";
      fc::mutable_variant_object nested = released_user_data( true );
      nested[ "nested" ] = fc::mutable_variant_object( "a", 1 );
      BOOST_CHECK_EQUAL( problem( nested ), not_scalar );
      fc::mutable_variant_object array = released_user_data( true );
      array[ "array" ] = fc::variants{ fc::variant( 1 ) };
      BOOST_CHECK_EQUAL( problem( array ), not_scalar );
      for( char type : { char( fc::variant::blob_type ), char( 9 ) } )
      {
        std::vector< char > other_type = packed_unsigned_int( 1 );
        append( other_type, { 1, 'k', type, 0 } );
        const char* found = find_hello_payload_problem( hello_with_raw_user_data( legacy, other_type ), legacy );
        BOOST_CHECK_EQUAL( std::string( found ? found : "" ), not_scalar );
      }
    }
}

/// a count or a string length that declares more bytes than follow is refused before anything is sized by it
BOOST_AUTO_TEST_CASE( hello_declared_lengths_refused )
{
  for( bool legacy : { false, true } )
    BOOST_TEST_CONTEXT( "legacy " << legacy )
    {
      // user_agent claiming 15 MiB, under fc's own allocation limit
      std::vector< char > long_agent = packed_unsigned_int( 15 * 1024 * 1024 );
      long_agent.resize( 200, 'a' );
      BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( long_agent, legacy ) ), "malformed user_agent in hello message" );

      std::vector< char > long_key = packed_unsigned_int( 1 );
      append( long_key, packed_unsigned_int( 1024 * 1024 ) );
      append( long_key, std::vector< char >( 16, 'k' ) );
      BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( hello_with_raw_user_data( legacy, long_key ), legacy ) ),
                         "malformed user_data key in hello message" );

      std::vector< char > long_value = packed_unsigned_int( 1 );
      append( long_value, packed_unsigned_int( 1 ) );
      long_value.push_back( 'k' );
      long_value.push_back( fc::variant::string_type );
      append( long_value, packed_unsigned_int( 1024 * 1024 ) );
      append( long_value, std::vector< char >( 16, 'v' ) );
      BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( hello_with_raw_user_data( legacy, long_value ), legacy ) ),
                         "user_data value in hello message is not a scalar or is malformed" );

      BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( hello_with_raw_user_data( legacy, packed_unsigned_int( UINT32_MAX ) ), legacy ) ),
                         "too many user_data entries in hello message" );

      // a well-formed hello cut short anywhere
      const std::vector< char > whole = legacy ? pack_legacy_hello( released_user_data( true ) ) : pack_hello( released_user_data( true ) );
      for( size_t size = 0; size < whole.size(); ++size )
        BOOST_CHECK_MESSAGE( find_hello_payload_problem( std::vector< char >( whole.begin(), whole.begin() + size ), legacy ) != nullptr,
                             "a hello cut to " << size << " bytes passed" );
    }

  std::vector< char > bad_family = pack_hello( fc::variant_object() );
  bad_family[ 1 + 4 + 4 ] = 0x05; // after the 4-byte user_agent "Hive" and the version
  BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( bad_family, false ) ), "invalid inbound address in hello message" );
}

/// the reason and the flag are read from a closing message whatever follows the flag, and the reason is cut to the
/// limit; the exception isn't decoded, so one that doesn't decode doesn't matter
BOOST_AUTO_TEST_CASE( closing_message_read_without_its_exception )
{
  const auto read = [&]( const message& m )
  {
    const fc::optional< closing_connection_message > closing = read_closing_connection_message( m.data );
    BOOST_REQUIRE( closing );
    BOOST_CHECK( !closing->error );
    return *closing;
  };

  // as nodes send it
  closing_connection_message sent = read( message( closing_connection_message( "bye", true, fc::exception( FC_LOG_MESSAGE( warn, "done" ) ) ) ) );
  BOOST_CHECK_EQUAL( sent.reason_for_closing, "bye" );
  BOOST_CHECK( sent.closing_due_to_error );
  BOOST_CHECK( !read( message( closing_connection_message( "quiet" ) ) ).closing_due_to_error );

  // an exception nested deeper than fc decodes
  const message deep( closing_connection_message( "deep", true,
                                                  fc::exception( FC_LOG_MESSAGE( warn, "${n}", ( "n", nested_variant( MAX_RECURSION_DEPTH + 5 ) ) ) ) ) );
  BOOST_CHECK_THROW( deep.as< closing_connection_message >(), fc::exception );
  BOOST_CHECK_EQUAL( read( deep ).reason_for_closing, "deep" );
  BOOST_CHECK( read( deep ).closing_due_to_error );

  // garbage after the flag, in place of the exception, filling the message
  message garbage( closing_connection_message( "garbage", true ) );
  garbage.data.pop_back(); // the absent exception
  garbage.data.resize( crafted_size, char( 0xff ) );
  BOOST_CHECK_THROW( garbage.as< closing_connection_message >(), fc::exception );
  BOOST_CHECK_EQUAL( read( garbage ).reason_for_closing, "garbage" );

  // a reason filling the message
  message long_reason( closing_connection_message( std::string( crafted_size, 'r' ), false ) );
  const closing_connection_message cut = read( long_reason );
  BOOST_CHECK_EQUAL( cut.reason_for_closing, std::string( GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH, 'r' ) );
  BOOST_CHECK( !cut.closing_due_to_error );

  // a reason claiming more bytes than follow, and a missing flag
  std::vector< char > short_reason = packed_unsigned_int( 1024 );
  short_reason.resize( 100, 'r' );
  BOOST_CHECK( !read_closing_connection_message( short_reason ) );
  std::vector< char > no_flag = packed_unsigned_int( 3 );
  append( no_flag, { 'b', 'y', 'e' } );
  BOOST_CHECK( !read_closing_connection_message( no_flag ) );
  BOOST_CHECK( !read_closing_connection_message( {} ) );
}

/// a leading count fits only if the bytes after it hold that many of the smallest element
BOOST_AUTO_TEST_CASE( leading_count_checked_against_bytes_left )
{
  const size_t element_size = fc::raw::pack_size( address_info() );
  address_message addresses;
  addresses.addresses.resize( 3 );
  BOOST_CHECK( leading_count_fits( message( addresses ).data, element_size ) );
  BOOST_CHECK( leading_count_fits( message( address_message() ).data, element_size ) );

  std::vector< char > claiming = packed_unsigned_int( 1000 );
  claiming.resize( claiming.size() + 999 * element_size );
  BOOST_CHECK( !leading_count_fits( claiming, element_size ) );
  claiming.resize( claiming.size() + element_size );
  BOOST_CHECK( leading_count_fits( claiming, element_size ) );
  BOOST_CHECK( !leading_count_fits( {}, 1 ) );
  BOOST_CHECK( !leading_count_fits( packed_unsigned_int( UINT32_MAX ), 1 ) );
}

/// the crafted messages of each kind, as large as a peer may send before its hello is accepted, are read in time and
/// memory bounded by the limits: a hello with thousands of entries is refused at its count before any entry is
/// looked at, and of a closing message no more than the reason's limit is copied
BOOST_AUTO_TEST_CASE( crafted_messages_read_at_bounded_cost )
{
  std::vector< char > many_entries = packed_unsigned_int( crafted_size / 4 );
  while( many_entries.size() + 4 <= crafted_size - 120 )
    append( many_entries, { 1, 'k', char( fc::variant::bool_type ), 1 } );
  const std::vector< char > crowded_hello = hello_with_raw_user_data( false, many_entries );
  BOOST_REQUIRE_GT( crowded_hello.size(), GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE );
  BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( crowded_hello, false ) ), "hello message too large" );
  // the same entry count within the size limit is refused at the count
  const std::vector< char > crowded_small = hello_with_raw_user_data( true, packed_unsigned_int( crafted_size / 4 ) );
  BOOST_CHECK_EQUAL( std::string( find_hello_payload_problem( crowded_small, true ) ), "too many user_data entries in hello message" );

  message closing( closing_connection_message( std::string( crafted_size / 2, 'r' ), true ) );
  closing.data.resize( crafted_size, char( 0x07 ) );

  std::vector< char > addresses = packed_unsigned_int( crafted_size );
  addresses.resize( crafted_size );

  require_bounded_time( "hello", [&]() { BOOST_REQUIRE( find_hello_payload_problem( crowded_hello, false ) ); } );
  require_bounded_time( "legacy hello", [&]() { BOOST_REQUIRE( find_hello_payload_problem( crowded_small, true ) ); } );
  require_bounded_time( "closing message", [&]()
  {
    BOOST_REQUIRE_EQUAL( read_closing_connection_message( closing.data )->reason_for_closing.size(), GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH );
  } );
  require_bounded_time( "address message", [&]() { BOOST_REQUIRE( !leading_count_fits( addresses, fc::raw::pack_size( address_info() ) ) ); } );
}

BOOST_AUTO_TEST_SUITE_END()
