#include <boost/test/unit_test.hpp>

#include <graphene/net/config.hpp>
#include <graphene/net/peer_database.hpp>

#include <hive/utilities/tempdir.hpp>

#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <fc/log/appender.hpp>
#include <fc/log/logger.hpp>
#include <fc/thread/thread.hpp>

#include <boost/algorithm/string/predicate.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

using graphene::net::peer_database;
using graphene::net::potential_peer_record;
using fc::ip::endpoint;

namespace {

class capturing_appender : public fc::appender
{
public:
  std::vector<std::string> messages;

  void log( const fc::log_message& m ) override { messages.push_back( m.get_message() ); }
};

/// Collects what peer_database logs while in scope, so a test can check what an operator would see.
class log_capture
{
public:
  log_capture() : _logger( fc::logger::get() ), _previous_level( _logger.get_log_level() ), _appender( new capturing_appender )
  {
    _logger.set_log_level( fc::log_level::all );
    _logger.add_appender( _appender );
  }

  ~log_capture()
  {
    _logger.remove_appender( _appender );
    _logger.set_log_level( _previous_level );
  }

  const std::vector<std::string>& messages() const { return static_cast<const capturing_appender&>( *_appender ).messages; }

  std::vector<std::string> messages_containing( const std::string& text ) const
  {
    std::vector<std::string> result;
    for( const std::string& m : messages() )
      if( boost::algorithm::contains( m, text ) )
        result.push_back( m );
    return result;
  }

private:
  fc::logger _logger;
  fc::log_level _previous_level;
  fc::shared_ptr<fc::appender> _appender;
};

const char* const clean_database_text = "starting with a clean database";

void write_file( const fc::path& file, const std::string& content )
{
  std::ofstream out( file.string() );
  out << content;
}

const char* const own_and_other_peers_json = R"([
      {"endpoint":"[fd5e:6::30]:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0},
      {"endpoint":"172.30.66.30:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0},
      {"endpoint":"172.30.66.20:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"last_connection_succeeded","last_connection_attempt_time":"2026-01-01T00:00:00","number_of_successful_connection_attempts":1,"number_of_failed_connection_attempts":0}
    ])";

std::vector<endpoint> endpoints_in_file( const fc::path& file )
{
  const fc::variants records = fc::json::from_file( file, fc::json::format_validation_mode::full ).get_array();
  std::vector<endpoint> result;
  for( const fc::variant& record : records )
    result.push_back( record.as<potential_peer_record>().endpoint );
  return result;
}

/// the most bytes one record of peers.json may take: the file limit shared out over the records it may hold
const size_t max_record_json_size = GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE / GRAPHENE_NET_MAX_PEERDB_SIZE;

/// An error as a peer's reason text arrives in it: @p reason as an argument of its one message, the text also in
/// what() and in an extension
fc::exception error_with_reason( const std::string& reason )
{
  fc::exception error( FC_LOG_MESSAGE( warn, "Peer disconnected us: ${reason}", ( reason ) ), fc::unspecified_exception_code,
                       "remote_error", reason );
  error.set_extension( "reason", reason );
  return error;
}

endpoint ipv4_endpoint( uint32_t address, uint16_t port ) { return endpoint( fc::ip::address( address ), port ); }

potential_peer_record heard_of( const endpoint& ep, uint32_t seen )
{
  return potential_peer_record( ep, fc::time_point_sec( seen ) );
}

/// a record whose endpoint we dialed and that completed the hello exchange: verified
potential_peer_record answered( const endpoint& ep, uint32_t seen )
{
  potential_peer_record record( ep, fc::time_point_sec( seen ), graphene::net::last_connection_succeeded );
  record.number_of_successful_connection_attempts = 1;
  graphene::net::record_verified_connection( record );
  return record;
}

potential_peer_record heard_from( const endpoint& ep, const fc::ip::address& source )
{
  potential_peer_record record( ep, fc::time_point_sec( fc::time_point::now() ) );
  record.source = source;
  return record;
}

/// how many unverified records of @p db have a source of @p sources
size_t records_from( const peer_database& db, const std::set<fc::ip::address>& sources )
{
  size_t count = 0;
  for( auto iter = db.begin(); iter != db.end(); ++iter )
    count += iter->source && sources.count( *iter->source ) && !graphene::net::is_verified( *iter ) ? 1 : 0;
  return count;
}

/// how many records of @p db are unverified
size_t unverified_records( const peer_database& db )
{
  size_t count = 0;
  for( auto iter = db.begin(); iter != db.end(); ++iter )
    count += graphene::net::is_verified( *iter ) ? 0 : 1;
  return count;
}

/// returns once the time a record is learned at (seconds) has passed the one it is now
void wait_for_next_second()
{
  const fc::time_point_sec started( fc::time_point::now() );
  while( fc::time_point_sec( fc::time_point::now() ) <= started )
    fc::usleep( fc::milliseconds( 20 ) );
}

std::set<endpoint> endpoints_in( const peer_database& db )
{
  std::set<endpoint> result;
  for( auto iter = db.begin(); iter != db.end(); ++iter )
    result.insert( iter->endpoint );
  return result;
}

} // namespace

BOOST_AUTO_TEST_SUITE( peer_database_tests )

/// A record's last_error holds at most GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH bytes of its text, however long the
/// reason in it: what update_entry() stores, and what is written, is bounded, and keeps the reason's beginning
BOOST_AUTO_TEST_CASE( long_error_is_cut_in_the_record_and_the_file )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const std::string reason = "first words " + std::string( 2 * 1024 * 1024, 'x' );
  const endpoint ep = endpoint::from_string( "192.168.1.10:2001" );
  {
    peer_database db;
    db.open( peers_file );
    potential_peer_record record( ep );
    record.last_error = error_with_reason( reason );
    db.update_entry( record );

    const fc::optional<potential_peer_record> stored = db.lookup_entry_for_endpoint( ep );
    BOOST_REQUIRE( stored && stored->last_error );
    const std::string text = stored->last_error->to_string();
    BOOST_CHECK_NE( text.find( "Peer disconnected us: first words xxx" ), std::string::npos );
    BOOST_CHECK_LE( text.size(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH + GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH + 1 );
    BOOST_CHECK_EQUAL( stored->last_error->code(), fc::unspecified_exception_code );
    BOOST_CHECK_LE( fc::json::to_string( *stored ).size(), max_record_json_size );
    db.close();
  }
  BOOST_CHECK_LE( fc::file_size( peers_file ), max_record_json_size );
}

/// bounded_peer_error() keeps an error that is small already as it is, and bounding a bounded error changes nothing,
/// so a record stored again and again keeps its error's time and text
BOOST_AUTO_TEST_CASE( bounding_is_idempotent )
{
  const fc::exception small( FC_LOG_MESSAGE( info, "Peer rejected our connection, reason: ${reason} (${code})",
                                             ( "reason", "full" )( "code", 3 ) ) );
  const fc::exception kept = graphene::net::bounded_peer_error( small );
  BOOST_CHECK_EQUAL( kept.to_string(), small.to_string() );
  BOOST_CHECK( kept.get_log().front().get_context().get_timestamp() == small.get_log().front().get_context().get_timestamp() );

  const fc::exception once = graphene::net::bounded_peer_error( error_with_reason( std::string( 100000, 'y' ) ) );
  const fc::exception twice = graphene::net::bounded_peer_error( once );
  BOOST_CHECK_EQUAL( fc::json::to_string( fc::variant( once ) ), fc::json::to_string( fc::variant( twice ) ) );
  BOOST_CHECK( once.get_extensions().size() == 0 );
}

/// A full database of records whose errors are as large as kept, every byte of them escaped in JSON, is written in a
/// file within GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE that loads back whole; the time the write takes (on the p2p thread
/// in a node) is reported
BOOST_AUTO_TEST_CASE( full_database_of_largest_records_is_written_within_the_file_limit )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const std::string escaped( 4 * GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH, '\x01' );
  {
    peer_database db;
    db.open( peers_file );
    for( uint32_t i = 0; i < GRAPHENE_NET_MAX_PEERDB_SIZE; ++i )
    {
      potential_peer_record record = heard_of( ipv4_endpoint( 0x0a000000 + i, 2001 ), 1000 + i );
      record.last_failed_time = fc::time_point_sec( 2000 + i );
      record.last_error = error_with_reason( escaped );
      db.update_entry( record );
    }
    BOOST_REQUIRE_EQUAL( db.size(), size_t( GRAPHENE_NET_MAX_PEERDB_SIZE ) );
    const auto began = std::chrono::steady_clock::now();
    db.close();
    const auto elapsed = std::chrono::steady_clock::now() - began;
    BOOST_TEST_MESSAGE( "writing " << GRAPHENE_NET_MAX_PEERDB_SIZE << " records of " << fc::file_size( peers_file ) << " bytes took "
                        << std::chrono::duration_cast<std::chrono::milliseconds>( elapsed ).count() << " ms" );
  }
  BOOST_CHECK_LE( fc::file_size( peers_file ), uint64_t( GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE ) );
  peer_database reloaded;
  reloaded.open( peers_file );
  BOOST_CHECK_EQUAL( reloaded.size(), size_t( GRAPHENE_NET_MAX_PEERDB_SIZE ) );
}

/// A record an older build wrote with an error of any size is loaded with that error cut, not skipped
BOOST_AUTO_TEST_CASE( long_error_written_by_older_build_is_cut_on_load )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  potential_peer_record old_record( endpoint::from_string( "192.168.1.10:2001" ), fc::time_point_sec( 1000 ) );
  old_record.last_error = error_with_reason( "older " + std::string( 200000, 'z' ) );
  const potential_peer_record other( endpoint::from_string( "192.168.1.11:2001" ), fc::time_point_sec( 1000 ) );
  fc::json::save_to_file( std::vector<potential_peer_record>{ old_record, other }, peers_file );
  BOOST_REQUIRE_GT( fc::file_size( peers_file ), 200000u );

  peer_database db;
  db.open( peers_file );
  BOOST_REQUIRE_EQUAL( db.size(), 2u );
  const fc::optional<potential_peer_record> loaded = db.lookup_entry_for_endpoint( old_record.endpoint );
  BOOST_REQUIRE( loaded && loaded->last_error );
  const std::string text = loaded->last_error->to_string();
  BOOST_CHECK_NE( text.find( "Peer disconnected us: older zzz" ), std::string::npos );
  BOOST_CHECK_LE( text.size(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH + GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH + 1 );
  BOOST_CHECK_LE( fc::json::to_string( *loaded ).size(), max_record_json_size );
}

/// A peers.json larger than GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE is not parsed: the database starts empty, with a warning
BOOST_AUTO_TEST_CASE( oversized_file_is_skipped_with_a_warning )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  {
    std::ofstream out( peers_file.string() );
    out << R"([{"endpoint":"192.168.1.10:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0})";
    out << std::string( GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE, ' ' ) << "]";
  }

  log_capture log;
  peer_database db;
  db.open( peers_file );

  BOOST_CHECK_EQUAL( db.size(), 0u );
  const auto warnings = log.messages_containing( "not reading peer database file" );
  BOOST_REQUIRE_EQUAL( warnings.size(), 1u );
  BOOST_CHECK( boost::algorithm::contains( warnings.front(), peers_file.generic_string() ) );
}

/// Past GRAPHENE_NET_MAX_PEERDB_SIZE records a new endpoint takes the place of the unverified record learned least
/// recently, never that of an endpoint the eviction guard keeps, nor, while GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS
/// unverified records are held, that of a verified one for one only heard of
BOOST_AUTO_TEST_CASE( full_database_evicts_the_oldest_record_not_kept )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  std::set<endpoint> kept, answering, old_heard_of;
  peer_database db;
  db.set_eviction_guard( [&kept]( const endpoint& ep ) { return kept.count( ep ) != 0; } );
  db.open( dir.path() / "peers.json" );
  for( uint32_t i = 0; i < bound; ++i )
  {
    const endpoint ep = ipv4_endpoint( 0x0a000000 + i, 2001 );
    if( i < 50 )
    {
      kept.insert( ep );
      db.update_entry( heard_of( ep, 0 ) );
    }
    else if( i < 100 )
    {
      answering.insert( ep );
      db.update_entry( answered( ep, 1 ) );
    }
    else
    {
      old_heard_of.insert( ep );
      db.update_entry( heard_of( ep, 2 + i ) );
    }
  }
  BOOST_REQUIRE_EQUAL( db.size(), size_t( bound ) );

  std::vector<endpoint> fed;
  const auto began = std::chrono::steady_clock::now();
  for( uint32_t i = 0; i < 3 * bound; ++i )
  {
    fed.push_back( ipv4_endpoint( 0x0b000000 + i, 2001 ) );
    db.update_entry( heard_of( fed.back(), 100000 + i ) );
  }
  const auto elapsed = std::chrono::steady_clock::now() - began;
  BOOST_TEST_MESSAGE( "storing " << 3 * bound << " endpoints in a full database took "
                      << std::chrono::duration_cast<std::chrono::milliseconds>( elapsed ).count() << " ms" );

  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  const std::set<endpoint> stored = endpoints_in( db );
  for( const endpoint& ep : kept )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "kept " << std::string( ep ) << " was evicted" );
  for( const endpoint& ep : answering )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "answering " << std::string( ep ) << " was evicted" );
  for( const endpoint& ep : old_heard_of )
    BOOST_CHECK_MESSAGE( !stored.count( ep ), "old " << std::string( ep ) << " was kept" );
  // the newest of those fed fill the places left
  for( size_t i = 0; i < fed.size(); ++i )
    BOOST_CHECK_EQUAL( stored.count( fed[ i ] ), i >= fed.size() - ( bound - 100 ) ? 1u : 0u );

  // a verified newcomer takes an unverified place while more than the reserved ones are held, the one learned least
  // recently
  const endpoint answering_newcomer = ipv4_endpoint( 0x0c000001, 2001 );
  db.update_entry( answered( answering_newcomer, 300000 ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( answering_newcomer ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( fed[ fed.size() - ( bound - 100 ) ] ) );
  for( const endpoint& ep : answering )
    BOOST_CHECK( db.lookup_entry_for_endpoint( ep ) );
  for( const endpoint& ep : kept )
    BOOST_CHECK( db.lookup_entry_for_endpoint( ep ) );
  db.close();
}

/// A peers.json record this build cannot convert (malformed, truncated, or written in a newer
/// format) must cost only that record: the readable records around it are still loaded.
BOOST_AUTO_TEST_CASE( unreadable_record_does_not_discard_the_others )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  {
    std::ofstream out( peers_file.string() );
    out << R"([
      {"endpoint":"192.168.1.10:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"last_connection_succeeded","last_connection_attempt_time":"2026-01-01T00:00:00","number_of_successful_connection_attempts":3,"number_of_failed_connection_attempts":0},
      {"endpoint":"not-an-endpoint","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0},
      {"endpoint":"[2607:5300:203:1::1]:2001","last_seen_time":"2026-01-02T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0}
    ])";
  }

  log_capture log;
  peer_database db;
  db.open( peers_file );

  BOOST_REQUIRE_EQUAL( db.size(), 2u );

  BOOST_REQUIRE( log.messages_containing( clean_database_text ).empty() );
  const auto skipped = log.messages_containing( "skipping unreadable record" );
  BOOST_REQUIRE_EQUAL( skipped.size(), 1u );
  BOOST_REQUIRE( boost::algorithm::contains( skipped.front(), "not-an-endpoint" ) );

  const auto ipv4 = db.lookup_entry_for_endpoint( endpoint::from_string( "192.168.1.10:2001" ) );
  BOOST_REQUIRE( ipv4.valid() );
  BOOST_REQUIRE_EQUAL( ipv4->number_of_successful_connection_attempts, 3u );

  const auto ipv6 = db.lookup_entry_for_endpoint( endpoint::from_string( "[2607:5300:203:1::1]:2001" ) );
  BOOST_REQUIRE( ipv6.valid() );
  BOOST_REQUIRE( ipv6->last_seen_time == fc::time_point_sec::from_iso_string( "2026-01-02T00:00:00" ) );
}

/// When peers.json cannot be read as a whole the node starts with an empty database, and the log line
/// must say which file it was and why, so a truncated file can be told apart from other failures.
BOOST_AUTO_TEST_CASE( truncated_file_logs_the_parse_error )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  write_file( peers_file, R"([
      {"endpoint":"192.168.1.10:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"last_conn)" );

  log_capture log;
  peer_database db;
  db.open( peers_file );

  BOOST_REQUIRE_EQUAL( db.size(), 0u );
  const auto errors = log.messages_containing( clean_database_text );
  BOOST_REQUIRE_EQUAL( errors.size(), 1u );
  BOOST_TEST_MESSAGE( errors.front() );
  BOOST_REQUIRE( boost::algorithm::contains( errors.front(), peers_file.generic_string() ) );
  BOOST_REQUIRE( boost::algorithm::contains( errors.front(), "EOF" ) );
}

BOOST_AUTO_TEST_CASE( non_array_file_logs_the_type_error )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  write_file( peers_file, R"({"endpoint":"192.168.1.10:2001"})" );

  log_capture log;
  peer_database db;
  db.open( peers_file );

  BOOST_REQUIRE_EQUAL( db.size(), 0u );
  const auto errors = log.messages_containing( clean_database_text );
  BOOST_REQUIRE_EQUAL( errors.size(), 1u );
  BOOST_TEST_MESSAGE( errors.front() );
  BOOST_REQUIRE( boost::algorithm::contains( errors.front(), peers_file.generic_string() ) );
  BOOST_REQUIRE( boost::algorithm::contains( errors.front(), "Invalid cast from object_type to Array" ) );
}

/// Peers advertise this node's own address back to it; storing it would make the node dial itself.
BOOST_AUTO_TEST_CASE( own_endpoint_is_never_inserted )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  peer_database db;
  db.open( dir.path() / "peers.json" );

  const endpoint own = endpoint::from_string( "[fd5e:6::30]:2001" );
  const endpoint same_host_other_port = endpoint::from_string( "[fd5e:6::30]:2002" );
  BOOST_REQUIRE( db.add_own_endpoint( own ) );
  BOOST_REQUIRE( !db.add_own_endpoint( own ) );
  BOOST_REQUIRE( db.is_own_endpoint( own ) );
  BOOST_REQUIRE( !db.is_own_endpoint( same_host_other_port ) );

  db.update_entry( db.lookup_or_create_entry_for_endpoint( own ) );
  db.update_entry( db.lookup_or_create_entry_for_endpoint( same_host_other_port ) );

  BOOST_REQUIRE_EQUAL( db.size(), 1u );
  BOOST_REQUIRE( !db.lookup_entry_for_endpoint( own ).valid() );
  BOOST_REQUIRE( db.lookup_entry_for_endpoint( same_host_other_port ).valid() );
  db.close();
}

/// An own endpoint learned while the node runs is removed from the entries already loaded, so
/// peers.json written at shutdown no longer contains it.
BOOST_AUTO_TEST_CASE( own_endpoint_learned_after_load_is_not_written )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  write_file( peers_file, own_and_other_peers_json );

  peer_database db;
  db.open( peers_file );
  BOOST_REQUIRE_EQUAL( db.size(), 3u );

  db.add_own_endpoint( endpoint::from_string( "[fd5e:6::30]:2001" ) );
  db.add_own_endpoint( endpoint::from_string( "172.30.66.30:2001" ) );
  BOOST_REQUIRE_EQUAL( db.size(), 1u );
  db.close();

  const std::vector<endpoint> written = endpoints_in_file( peers_file );
  BOOST_REQUIRE_EQUAL( written.size(), 1u );
  BOOST_REQUIRE( written.front() == endpoint::from_string( "172.30.66.20:2001" ) );
}

/// peers.json written by an older version may contain the node's own endpoints; known ones are
/// dropped on load and the cleaned database is what gets written back.
BOOST_AUTO_TEST_CASE( own_endpoint_persisted_by_older_version_is_dropped_on_load )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  write_file( peers_file, own_and_other_peers_json );

  peer_database db;
  db.add_own_endpoint( endpoint::from_string( "[fd5e:6::30]:2001" ) );
  db.add_own_endpoint( endpoint::from_string( "172.30.66.30:2001" ) );
  db.open( peers_file );

  BOOST_REQUIRE_EQUAL( db.size(), 1u );
  BOOST_REQUIRE( db.lookup_entry_for_endpoint( endpoint::from_string( "172.30.66.20:2001" ) ).valid() );
  db.close();

  const std::vector<endpoint> written = endpoints_in_file( peers_file );
  BOOST_REQUIRE_EQUAL( written.size(), 1u );
  BOOST_REQUIRE( written.front() == endpoint::from_string( "172.30.66.20:2001" ) );
}

/// A record whose endpoint no peer may give is dropped when the file is loaded: port 0, unspecified, multicast,
/// 0.0.0.0/8, 100.64.0.0/10, 240.0.0.0/4, IPv4-compatible and translated loopback or private addresses, in IPv4-mapped
/// form too. Public, private and loopback endpoints, which peers on their networks give, are kept
BOOST_AUTO_TEST_CASE( refused_endpoints_dropped_on_load )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const std::vector<std::string> refused = { "203.0.113.7:0", "0.0.0.0:2001", "[::]:2001", "224.0.0.1:2001", "[ff02::1]:2001",
                                             "0.1.2.3:2001", "100.64.0.1:2001", "240.0.0.1:2001", "[::ffff:0.0.0.0]:2001",
                                             "[::7f00:1]:2001", "[64:ff9b::c0a8:105]:2001", "[2002:7f00:1::1]:2001" };
  const std::vector<std::string> kept = { "203.0.113.7:2001", "192.168.1.10:2001", "127.0.0.1:2001", "[fd00::5]:2001",
                                          "[::ffff:203.0.113.8]:2001", "[2001:db8::7]:2001" };
  std::vector<potential_peer_record> records;
  for( const std::vector<std::string>* list : { &refused, &kept } )
    for( const std::string& text : *list )
      records.push_back( heard_of( endpoint::from_string( text ), 1000 ) );
  fc::json::save_to_file( records, peers_file );

  peer_database db;
  db.open( peers_file );

  std::set<endpoint> expected;
  for( const std::string& text : kept )
    expected.insert( endpoint::from_string( text ) );
  BOOST_CHECK( endpoints_in( db ) == expected );
  for( const std::string& text : refused )
    BOOST_CHECK_MESSAGE( !db.lookup_entry_for_endpoint( endpoint::from_string( text ) ).valid(), text );
}

/// A time a record was seen that lies ahead, as a peer's address message may give it, is stored as now, by update_entry()
/// as by open(). Such records are then the least recently seen ones once time passes, and a full database evicts them
/// for endpoints heard of later, as the eviction order says, instead of each newcomer taking the place of the last
BOOST_AUTO_TEST_CASE( last_seen_time_ahead_is_stored_as_now )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t ahead = fc::time_point_sec( fc::time_point::now() + fc::days( 365 ) ).sec_since_epoch();
  peer_database db;
  db.open( peers_file );
  for( uint32_t i = 0; i < bound; ++i )
    db.update_entry( heard_of( ipv4_endpoint( 0x0a000000 + i, 2001 ), ahead ) );
  BOOST_REQUIRE_EQUAL( db.size(), size_t( bound ) );
  fc::time_point_sec latest_stored;
  for( auto iter = db.begin(); iter != db.end(); ++iter )
    latest_stored = std::max( latest_stored, iter->last_seen_time );
  BOOST_CHECK_LE( latest_stored.sec_since_epoch(), fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() );

  // endpoints heard of a second later are newer than all of those
  while( fc::time_point_sec( fc::time_point::now() ) <= latest_stored )
    fc::usleep( fc::milliseconds( 50 ) );
  const endpoint first_newcomer = ipv4_endpoint( 0x0b000000, 2001 );
  const endpoint second_newcomer = ipv4_endpoint( 0x0b000001, 2001 );
  db.update_entry( heard_of( first_newcomer, fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() ) );
  db.update_entry( heard_of( second_newcomer, fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK_MESSAGE( db.lookup_entry_for_endpoint( first_newcomer ).valid(), "the first newcomer was evicted for the second" );
  BOOST_CHECK( db.lookup_entry_for_endpoint( second_newcomer ).valid() );
  db.close();

  fc::json::save_to_file( std::vector<potential_peer_record>{ heard_of( ipv4_endpoint( 0x0c000000, 2001 ), ahead ) }, peers_file );
  peer_database loaded;
  loaded.open( peers_file );
  const fc::optional<potential_peer_record> record = loaded.lookup_entry_for_endpoint( ipv4_endpoint( 0x0c000000, 2001 ) );
  BOOST_REQUIRE( record.valid() );
  BOOST_CHECK_LE( record->last_seen_time.sec_since_epoch(), fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() );
}

/// Records learned from one source, however many, take at most GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE places, the
/// /24 of an IPv4 source (and the /48 of an IPv6 one) counted as one source, and never one past
/// GRAPHENE_NET_MAX_PEERDB_SIZE, kept by the eviction guard or not; the records that answered our dial and those from
/// other sources stay. A completed handshake on a connection the peer opened makes no record one that answered
BOOST_AUTO_TEST_CASE( one_source_keeps_to_its_share )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE;
  peer_database db;
  // the endpoints at port 3000 are those of connections held
  db.set_eviction_guard( []( const endpoint& ep ) { return ep.port() == 3000; } );
  db.open( dir.path() / "peers.json" );

  std::set<endpoint> answering, from_others;
  for( uint32_t i = 0; i < 200; ++i )
  {
    answering.insert( ipv4_endpoint( 0x0a000000 + ( i << 8 ), 2001 ) );
    db.update_entry( answered( *answering.rbegin(), 1000 ) );
  }
  // ten other sources, 198.0.0.1 to 198.9.0.1, each under its shares
  for( uint32_t i = 0; i < bound - 200 - share; ++i )
  {
    from_others.insert( ipv4_endpoint( 0x0c000000 + ( i << 8 ), 2001 ) );
    db.update_entry( heard_from( *from_others.rbegin(), fc::ip::address( 0xc6000001 + ( ( i % 10 ) << 16 ) ) ) );
  }
  // one whose own connection to us completed its handshake
  const endpoint inbound_only = ipv4_endpoint( 0x0d000001, 2001 );
  potential_peer_record inbound_record = heard_from( inbound_only, fc::ip::address( "198.51.100.7" ) );
  inbound_record.last_connection_disposition = graphene::net::last_connection_succeeded;
  db.update_entry( inbound_record );
  wait_for_next_second();

  // three of them from connections held
  const std::set<fc::ip::address> one_group = { fc::ip::address( "198.51.100.7" ), fc::ip::address( "198.51.100.200" ) };
  for( uint32_t i = 0; i < 15000; ++i )
  {
    const endpoint ep = ipv4_endpoint( 0x0b000000 + i, i < 3 ? 3000 : 2001 );
    db.update_entry( heard_from( ep, i % 2 ? *one_group.begin() : *one_group.rbegin() ) );
    BOOST_REQUIRE_LE( db.size(), size_t( bound ) );
  }

  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK_EQUAL( records_from( db, one_group ), size_t( share ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( inbound_only ) );
  // those of the connections held and the newest
  for( uint32_t i = 0; i < 3; ++i )
    BOOST_CHECK( db.lookup_entry_for_endpoint( ipv4_endpoint( 0x0b000000 + i, 3000 ) ) );
  for( uint32_t i = 15000 - ( share - 3 ); i < 15000; ++i )
    BOOST_CHECK( db.lookup_entry_for_endpoint( ipv4_endpoint( 0x0b000000 + i, 2001 ) ) );
  const std::set<endpoint> stored = endpoints_in( db );
  for( const endpoint& ep : answering )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "answering " << std::string( ep ) << " was evicted" );
  for( const endpoint& ep : from_others )
    BOOST_CHECK_MESSAGE( stored.count( ep ), std::string( ep ) << " of another source was evicted" );

  // the /48 of an IPv6 source is one source
  const std::set<fc::ip::address> ipv6_one_group = { fc::ip::address( "2001:db8:1:1::1" ), fc::ip::address( "2001:db8:1:2::1" ) };
  for( uint32_t i = 0; i < 2 * share; ++i )
    db.update_entry( heard_from( ipv4_endpoint( 0x0e000000 + i, 2001 ), i % 2 ? *ipv6_one_group.begin() : *ipv6_one_group.rbegin() ) );
  BOOST_CHECK_EQUAL( records_from( db, ipv6_one_group ), size_t( share ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );

  // a record of the share that answers our dial leaves it, keeping its source, and keeps its place
  const endpoint dialed = ipv4_endpoint( 0x0e000000 + 2 * share - 1, 2001 );
  BOOST_REQUIRE( db.lookup_entry_for_endpoint( dialed ) );
  db.update_entry( answered( dialed, 2000 ) );
  BOOST_CHECK_EQUAL( records_from( db, ipv6_one_group ), size_t( share - 1 ) );
  for( uint32_t i = 0; i < share; ++i )
    db.update_entry( heard_from( ipv4_endpoint( 0x0f000000 + i, 2001 ), *ipv6_one_group.begin() ) );
  BOOST_CHECK_EQUAL( records_from( db, ipv6_one_group ), size_t( share ) );
  const fc::optional<potential_peer_record> dialed_record = db.lookup_entry_for_endpoint( dialed );
  BOOST_REQUIRE( dialed_record );
  BOOST_CHECK( dialed_record->source && *dialed_record->source == *ipv6_one_group.begin() );
  for( const endpoint& ep : answering )
    BOOST_CHECK_MESSAGE( db.lookup_entry_for_endpoint( ep ), "answering " << std::string( ep ) << " was evicted" );
  db.close();
}

/// Records are evicted in the order this node learned them, by its own clock: a time a peer gives (last_seen_time),
/// far ahead or long past, moves no record in it, and an unverified one goes before older verified ones
BOOST_AUTO_TEST_CASE( eviction_ignores_the_time_a_peer_gives )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t verified = bound - GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS - 50;
  const uint32_t ahead = fc::time_point_sec( fc::time_point::now() + fc::days( 365 ) ).sec_since_epoch();
  peer_database db;
  db.open( dir.path() / "peers.json" );

  const endpoint learned_first = ipv4_endpoint( 0x0a000000, 2001 );
  db.update_entry( heard_of( learned_first, fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() ) );
  std::set<endpoint> answering, heard_with_first;
  for( uint32_t i = 1; i <= verified; ++i )
  {
    answering.insert( ipv4_endpoint( 0x0a000000 + i, 2001 ) );
    db.update_entry( answered( *answering.rbegin(), 1000 ) );
  }
  // learned no earlier than the first, at higher addresses
  for( uint32_t i = 0; i < bound - verified - 3; ++i )
  {
    heard_with_first.insert( ipv4_endpoint( 0x0a100000 + i, 2001 ) );
    db.update_entry( heard_of( *heard_with_first.rbegin(), fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() ) );
  }
  wait_for_next_second();
  const endpoint said_long_past = ipv4_endpoint( 0x0b000000, 2001 );
  const endpoint said_ahead = ipv4_endpoint( 0x0b000001, 2001 );
  db.update_entry( heard_of( said_long_past, 1 ) );
  db.update_entry( heard_of( said_ahead, ahead ) );
  BOOST_REQUIRE_EQUAL( db.size(), size_t( bound ) );

  // the one learned first goes first, though seen most recently by what it says
  const endpoint newcomer = ipv4_endpoint( 0x0c000000, 2001 );
  db.update_entry( heard_of( newcomer, fc::time_point_sec( fc::time_point::now() ).sec_since_epoch() ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( learned_first ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( said_long_past ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( said_ahead ) );

  // verified newcomers evict unverified records learned before those two, and no verified one
  for( uint32_t i = 1; i <= 3; ++i )
  {
    db.update_entry( answered( ipv4_endpoint( 0x0c000000 + i, 2001 ), 1000 ) );
    BOOST_CHECK( db.lookup_entry_for_endpoint( ipv4_endpoint( 0x0c000000 + i, 2001 ) ) );
  }
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( said_long_past ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( said_ahead ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( newcomer ) );
  const std::set<endpoint> stored = endpoints_in( db );
  BOOST_CHECK_EQUAL( std::count_if( heard_with_first.begin(), heard_with_first.end(), [&]( const endpoint& ep ) { return stored.count( ep ) != 0; } ),
                     long( heard_with_first.size() - 3 ) );
  for( const endpoint& ep : answering )
    BOOST_CHECK_MESSAGE( db.lookup_entry_for_endpoint( ep ), "answering " << std::string( ep ) << " was evicted" );
  db.close();
}

/// A peers.json holding more records than GRAPHENE_NET_MAX_PEERDB_SIZE, and larger than this build writes, is loaded
/// down to the bound: the records that answered our dial, then those learned most recently (a record with no time
/// learned, as an older build wrote it, counting as learned when last seen), each source at most its share
BOOST_AUTO_TEST_CASE( oversized_database_file_loads_the_best_records )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE;
  std::vector<potential_peer_record> records;
  std::set<endpoint> answering, newest, older, from_one_source;
  // unverified records seen most recently come first in the order the file is written in
  for( uint32_t i = 0; i < 3 * bound; ++i )
  {
    potential_peer_record record = heard_of( ipv4_endpoint( 0x0b000000 + i, 2001 ), 2000000 );
    record.last_learned_time = fc::time_point_sec( 1000000 + i );
    ( i >= 3 * bound - ( bound - 300 - share ) ? newest : older ).insert( record.endpoint );
    records.push_back( record );
  }
  for( uint32_t i = 0; i < 2 * share; ++i )
  {
    potential_peer_record record = heard_of( ipv4_endpoint( 0x0c000000 + i, 2001 ), 2000000 );
    record.last_learned_time = fc::time_point_sec( 1500000 + i );
    record.source = fc::ip::address( "198.51.100.7" );
    from_one_source.insert( record.endpoint );
    records.push_back( record );
  }
  for( uint32_t i = 0; i < 300; ++i )
  {
    // with no time learned
    records.push_back( answered( ipv4_endpoint( 0x0a000000 + i, 2001 ), 1000 ) );
    answering.insert( records.back().endpoint );
  }
  // a record of an endpoint that only connected to us
  potential_peer_record inbound_only = heard_of( ipv4_endpoint( 0x0d000000, 2001 ), 1000 );
  inbound_only.last_connection_disposition = graphene::net::last_connection_succeeded;
  records.push_back( inbound_only );
  fc::json::save_to_file( records, peers_file );
  {
    // larger than what this build writes
    std::string content;
    {
      std::ifstream in( peers_file.string() );
      content.assign( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
    }
    content.insert( content.rfind( ']' ), std::string( GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE, ' ' ) );
    write_file( peers_file, content );
  }
  BOOST_REQUIRE_GT( fc::file_size( peers_file ), uint64_t( GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE ) );

  peer_database db;
  db.open( peers_file );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  const std::set<endpoint> stored = endpoints_in( db );
  for( const endpoint& ep : answering )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "answering " << std::string( ep ) << " was not loaded" );
  for( const endpoint& ep : newest )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "newest " << std::string( ep ) << " was not loaded" );
  for( const endpoint& ep : older )
    BOOST_CHECK_MESSAGE( !stored.count( ep ), "older " << std::string( ep ) << " was loaded" );
  BOOST_CHECK_EQUAL( records_from( db, { fc::ip::address( "198.51.100.7" ) } ), size_t( share ) );
  // the newest of that source
  BOOST_CHECK( stored.count( ipv4_endpoint( 0x0c000000 + 2 * share - 1, 2001 ) ) );
  BOOST_CHECK( !stored.count( ipv4_endpoint( 0x0c000000, 2001 ) ) );
  BOOST_CHECK( !stored.count( inbound_only.endpoint ) );
  // the time learned of a record with none is the time it was last seen
  BOOST_CHECK( db.lookup_entry_for_endpoint( *answering.begin() )->last_learned_time == fc::time_point_sec( 1000 ) );
}

/// A record is verified only once a dial of ours completed the hello exchange: one that completed the key exchange only
/// is not. GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS failed dials in a row, or a time verified
/// GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC ago, make a verified record unverified again, and the database evicts such
/// records as unverified ones
BOOST_AUTO_TEST_CASE( verified_status_needs_a_completed_hello_and_ages )
{
  using graphene::net::is_verified;
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const fc::time_point_sec now( fc::time_point::now() );

  potential_peer_record key_exchange_only( ipv4_endpoint( 0x0a000000, 2001 ), now, graphene::net::last_connection_handshaking_failed );
  key_exchange_only.number_of_successful_connection_attempts = 1;
  key_exchange_only.last_connection_attempt_time = now;
  BOOST_CHECK( !is_verified( key_exchange_only ) );

  potential_peer_record failing = answered( ipv4_endpoint( 0x0a000001, 2001 ), now.sec_since_epoch() );
  BOOST_REQUIRE( is_verified( failing ) );
  for( uint32_t i = 1; i < GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS; ++i )
  {
    graphene::net::record_failed_dial( failing );
    BOOST_CHECK( is_verified( failing ) );
  }
  // a success in between starts the count over
  potential_peer_record recovered = failing;
  graphene::net::record_verified_connection( recovered );
  graphene::net::record_failed_dial( recovered );
  BOOST_CHECK( is_verified( recovered ) );
  graphene::net::record_failed_dial( failing );
  BOOST_CHECK( !is_verified( failing ) );

  potential_peer_record verified_long_ago = answered( ipv4_endpoint( 0x0a000002, 2001 ), now.sec_since_epoch() );
  verified_long_ago.last_verified_time = now - ( GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC + 60 );
  BOOST_CHECK( !is_verified( verified_long_ago ) );

  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  peer_database db;
  db.open( dir.path() / "peers.json" );
  db.update_entry( key_exchange_only );
  db.update_entry( failing );
  db.update_entry( verified_long_ago );
  const fc::optional<potential_peer_record> stored_long_ago = db.lookup_entry_for_endpoint( verified_long_ago.endpoint );
  BOOST_REQUIRE( stored_long_ago );
  BOOST_CHECK( stored_long_ago->last_verified_time == fc::time_point_sec() );
  wait_for_next_second();
  for( uint32_t i = 0; db.size() < bound; ++i )
    db.update_entry( heard_of( ipv4_endpoint( 0x0b000000 + i, 2001 ), now.sec_since_epoch() ) );

  // the three are the unverified records learned least recently
  for( uint32_t i = 0; i < 3; ++i )
    db.update_entry( heard_of( ipv4_endpoint( 0x0c000000 + i, 2001 ), now.sec_since_epoch() ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( key_exchange_only.endpoint ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( failing.endpoint ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( verified_long_ago.endpoint ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ipv4_endpoint( 0x0b000000, 2001 ) ) );
  db.close();
}

/// With every record verified, new unverified endpoints still take GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS places,
/// each that of the verified record verified least recently; past those they take unverified places, and a verified
/// newcomer takes a verified place
BOOST_AUTO_TEST_CASE( unverified_records_keep_their_reserved_places )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t reserved = GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS;
  peer_database db;
  db.open( dir.path() / "peers.json" );
  for( uint32_t i = 0; i < bound; ++i )
    db.update_entry( answered( ipv4_endpoint( 0x0a000000 + i, 2001 ), 1000 ) );
  BOOST_REQUIRE_EQUAL( unverified_records( db ), 0u );

  std::vector<endpoint> fed;
  for( uint32_t i = 0; i < reserved + 50; ++i )
  {
    fed.push_back( ipv4_endpoint( 0x0b000000 + i, 2001 ) );
    db.update_entry( heard_of( fed.back(), 2000 ) );
    if( i < reserved )
      BOOST_CHECK_MESSAGE( db.lookup_entry_for_endpoint( fed.back() ), std::string( fed.back() ) << " was not stored" );
  }
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK_EQUAL( unverified_records( db ), size_t( reserved ) );
  // past the reserved places each newcomer took the place of the one fed first
  for( size_t i = 0; i < fed.size(); ++i )
    BOOST_CHECK_EQUAL( db.lookup_entry_for_endpoint( fed[ i ] ).valid(), i >= 50 );

  const endpoint verified_newcomer = ipv4_endpoint( 0x0c000000, 2001 );
  db.update_entry( answered( verified_newcomer, 3000 ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( verified_newcomer ) );
  BOOST_CHECK_EQUAL( unverified_records( db ), size_t( reserved ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  db.close();
}

/// A new endpoint the eviction guard keeps (a seed or add-node target) takes the place of a record the guard doesn't
/// keep, verified or not, when no other new endpoint would get one; its failure record is stored over it
BOOST_AUTO_TEST_CASE( configured_endpoint_takes_a_place_in_a_full_database )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t reserved = GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS;
  std::set<endpoint> kept, answering;
  peer_database db;
  db.set_eviction_guard( [&kept]( const endpoint& ep ) { return kept.count( ep ) != 0; } );
  db.open( dir.path() / "peers.json" );
  for( uint32_t i = 0; i < bound - reserved; ++i )
  {
    answering.insert( ipv4_endpoint( 0x0a000000 + i, 2001 ) );
    db.update_entry( answered( *answering.rbegin(), 1000 ) );
  }
  // the unverified places all held by connected endpoints
  for( uint32_t i = 0; i < reserved; ++i )
  {
    kept.insert( ipv4_endpoint( 0x0b000000 + i, 2001 ) );
    db.update_entry( heard_of( *kept.rbegin(), 1000 ) );
  }
  BOOST_REQUIRE_EQUAL( db.size(), size_t( bound ) );

  const endpoint seed = ipv4_endpoint( 0x0c000000, 2001 );
  db.update_entry( heard_of( seed, 2000 ) );
  BOOST_CHECK_MESSAGE( !db.lookup_entry_for_endpoint( seed ), "an endpoint the guard doesn't keep took a verified place" );
  kept.insert( seed );
  db.update_entry( heard_of( seed, 2000 ) );
  BOOST_REQUIRE( db.lookup_entry_for_endpoint( seed ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  const std::set<endpoint> stored = endpoints_in( db );
  BOOST_CHECK_EQUAL( std::count_if( answering.begin(), answering.end(), [&]( const endpoint& ep ) { return stored.count( ep ) != 0; } ),
                     long( answering.size() - 1 ) );
  for( const endpoint& ep : kept )
    BOOST_CHECK( stored.count( ep ) );

  // down: its failed dial is recorded, and it stays
  potential_peer_record failed = *db.lookup_entry_for_endpoint( seed );
  failed.last_connection_disposition = graphene::net::last_connection_failed;
  failed.number_of_failed_connection_attempts++;
  failed.last_failed_time = fc::time_point::now();
  graphene::net::record_failed_dial( failed );
  db.update_entry( failed );
  const fc::optional<potential_peer_record> stored_seed = db.lookup_entry_for_endpoint( seed );
  BOOST_REQUIRE( stored_seed );
  BOOST_CHECK_EQUAL( stored_seed->number_of_failed_connection_attempts, 1u );
  db.close();
}

/// Ten groups of one network, ten /24s in one IPv4 /16 and ten /48s in one IPv6 /32, take at most
/// GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK places between them, each group under its own share, those given
/// last taking the places of those given first
BOOST_AUTO_TEST_CASE( one_source_network_keeps_to_its_share )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE;
  const uint32_t network_share = GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK;
  peer_database db;
  db.open( dir.path() / "peers.json" );

  std::set<fc::ip::address> ipv4_groups, ipv6_groups;
  for( uint32_t group = 0; group < 10; ++group )
  {
    ipv4_groups.insert( fc::ip::address( 0xc6120001 + ( group << 8 ) ) );
    ipv6_groups.insert( fc::ip::address( "2001:db8:" + std::to_string( group + 1 ) + "::1" ) );
  }
  uint32_t given = 0;
  for( const fc::ip::address& source : ipv4_groups )
    for( uint32_t i = 0; i < share; ++i, ++given )
      db.update_entry( heard_from( ipv4_endpoint( 0x0a000000 + given, 2001 ), source ) );
  const endpoint last_ipv4 = ipv4_endpoint( 0x0a000000 + given - 1, 2001 );
  for( const fc::ip::address& source : ipv6_groups )
    for( uint32_t i = 0; i < share; ++i, ++given )
      db.update_entry( heard_from( ipv4_endpoint( 0x0a000000 + given, 2001 ), source ) );
  const endpoint last_ipv6 = ipv4_endpoint( 0x0a000000 + given - 1, 2001 );

  BOOST_CHECK_LE( db.size(), size_t( bound ) );
  BOOST_CHECK_EQUAL( records_from( db, ipv4_groups ), size_t( network_share ) );
  BOOST_CHECK_EQUAL( records_from( db, ipv6_groups ), size_t( network_share ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( last_ipv4 ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( last_ipv6 ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( ipv4_endpoint( 0x0a000000, 2001 ) ) );
  db.close();
}

/// An endpoint given again refreshes its time learned only when a peer outside the group of the source it was first
/// stored from gives it
BOOST_AUTO_TEST_CASE( endpoint_given_again_by_its_source_group_keeps_its_time_learned )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  peer_database db;
  db.open( dir.path() / "peers.json" );
  const endpoint ep = ipv4_endpoint( 0x0a000000, 2001 );
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.100.7" ) ) );
  const fc::time_point_sec first_learned = db.lookup_entry_for_endpoint( ep )->last_learned_time;

  wait_for_next_second();
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.100.8" ) ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ep )->last_learned_time == first_learned );
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.100.7" ) ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ep )->last_learned_time == first_learned );

  wait_for_next_second();
  db.update_entry( heard_from( ep, fc::ip::address( "203.0.113.5" ) ) );
  const fc::optional<potential_peer_record> refreshed = db.lookup_entry_for_endpoint( ep );
  BOOST_REQUIRE( refreshed );
  BOOST_CHECK( refreshed->last_learned_time > first_learned );
  BOOST_CHECK( refreshed->source && *refreshed->source == fc::ip::address( "198.51.100.7" ) );
  db.close();
}

/// A peers.json as 1.28.8 and 1.28.9-rc2 write it, with no time learned, no time verified and no source, holding more
/// records than the bound: those with a dial history are loaded first, however far ahead the last_seen_time of the
/// others lies, each counting as learned at the earlier of its last_seen_time and last_connection_attempt_time
BOOST_AUTO_TEST_CASE( older_format_file_loads_dialed_records_first )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t ahead = fc::time_point_sec( fc::time_point::now() + fc::days( 365 ) ).sec_since_epoch();
  fc::variants records;
  const auto add_in_older_format = [&records]( const potential_peer_record& record )
  {
    fc::mutable_variant_object fields( fc::variant( record ).get_object() );
    for( const char* added : { "source", "last_learned_time", "last_verified_time", "number_of_failed_dials_since_verified" } )
      fields.erase( added );
    records.emplace_back( fields );
  };
  for( uint32_t i = 0; i < bound; ++i )
    add_in_older_format( heard_of( ipv4_endpoint( 0x0b000000 + i, 2001 ), ahead ) );
  std::set<endpoint> dialed;
  for( uint32_t i = 0; i < 300; ++i )
  {
    potential_peer_record record = heard_of( ipv4_endpoint( 0x0a000000 + i, 2001 ), 2000000 );
    record.last_connection_attempt_time = fc::time_point_sec( 1500000 );
    record.last_connection_disposition = graphene::net::last_connection_failed;
    record.number_of_failed_connection_attempts = 1;
    dialed.insert( record.endpoint );
    add_in_older_format( record );
  }
  fc::json::save_to_file( records, peers_file );

  peer_database db;
  db.open( peers_file );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  const std::set<endpoint> stored = endpoints_in( db );
  for( const endpoint& ep : dialed )
    BOOST_CHECK_MESSAGE( stored.count( ep ), "dialed " << std::string( ep ) << " was not loaded" );
  const fc::optional<potential_peer_record> loaded = db.lookup_entry_for_endpoint( *dialed.begin() );
  BOOST_REQUIRE( loaded );
  BOOST_CHECK( loaded->last_learned_time == fc::time_point_sec( 1500000 ) );
  BOOST_CHECK( !graphene::net::is_verified( *loaded ) );
}

/// A connection that completed its hello and then closed for a failure counts as a failed dial: a completed hello
/// verifies the record but keeps its failed dials, so GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS such connections in
/// a row make it unverified; only a connection held for the refresh interval (record_verified_connection()) clears them
BOOST_AUTO_TEST_CASE( completed_hello_keeps_the_failed_dials )
{
  using graphene::net::is_verified;
  const fc::time_point_sec now( fc::time_point::now() );
  potential_peer_record record( ipv4_endpoint( 0x0a000000, 2001 ), now, graphene::net::last_connection_succeeded );
  for( uint32_t i = 0; i < GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS; ++i )
  {
    graphene::net::record_completed_hello( record );
    BOOST_CHECK( is_verified( record ) );
    BOOST_CHECK_EQUAL( record.number_of_failed_dials_since_verified, i );
    graphene::net::record_failed_dial( record );
  }
  BOOST_CHECK( !is_verified( record ) );
  BOOST_CHECK( record.last_verified_time == fc::time_point_sec() );

  graphene::net::record_completed_hello( record );
  graphene::net::record_verified_connection( record );
  BOOST_CHECK( is_verified( record ) );
  BOOST_CHECK_EQUAL( record.number_of_failed_dials_since_verified, 0u );
}

/// The record of an active outbound connection is due for a refresh of its time verified once that is
/// GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC old, or when it holds none; the refresh keeps it verified past
/// GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC and clears its failed dials
BOOST_AUTO_TEST_CASE( active_connection_is_refreshed_periodically )
{
  using graphene::net::is_due_for_verified_refresh;
  static_assert( GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC < GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC / 2,
                 "a connection is refreshed well before its record expires" );
  const fc::time_point_sec now( fc::time_point::now() );
  potential_peer_record record = answered( ipv4_endpoint( 0x0a000000, 2001 ), now.sec_since_epoch() );
  BOOST_CHECK( !is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );
  record.last_verified_time = now - ( GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC - 60 );
  BOOST_CHECK( !is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );
  record.last_verified_time = now - GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC;
  BOOST_CHECK( is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );
  record.last_verified_time = fc::time_point_sec();
  BOOST_CHECK( is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );

  record.last_verified_time = now - ( GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC - 60 );
  record.number_of_failed_dials_since_verified = 3;
  BOOST_REQUIRE( is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );
  graphene::net::record_verified_connection( record );
  BOOST_CHECK( !is_due_for_verified_refresh( record, GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC ) );
  BOOST_CHECK_GE( record.last_verified_time.sec_since_epoch(), now.sec_since_epoch() );
  BOOST_CHECK_EQUAL( record.number_of_failed_dials_since_verified, 0u );
}

/// An endpoint given again from another /24 of the /16 of the source it was first stored from keeps its time learned,
/// so a source alternating between two groups of one network can't keep its records the freshest; one from another
/// network refreshes it
BOOST_AUTO_TEST_CASE( endpoint_given_again_by_its_source_network_keeps_its_time_learned )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  peer_database db;
  db.open( dir.path() / "peers.json" );
  const endpoint ep = ipv4_endpoint( 0x0a000000, 2001 );
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.100.7" ) ) );
  const fc::time_point_sec first_learned = db.lookup_entry_for_endpoint( ep )->last_learned_time;

  wait_for_next_second();
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.101.7" ) ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ep )->last_learned_time == first_learned );
  wait_for_next_second();
  db.update_entry( heard_from( ep, fc::ip::address( "198.51.200.7" ) ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ep )->last_learned_time == first_learned );

  wait_for_next_second();
  db.update_entry( heard_from( ep, fc::ip::address( "198.52.100.7" ) ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( ep )->last_learned_time > first_learned );
  db.close();
}

/// A record of peers.json with no time learned and a last_seen_time far ahead, as an older build may have written it,
/// or with a time learned ahead, loads learned at the oldest time, which it keeps when written and loaded again: after
/// a record learned at a past time, and the first unverified one a full database evicts
BOOST_AUTO_TEST_CASE( record_with_a_time_ahead_loads_as_the_oldest )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  const uint32_t bound = GRAPHENE_NET_MAX_PEERDB_SIZE;
  const uint32_t ahead = fc::time_point_sec( fc::time_point::now() + fc::days( 365 ) ).sec_since_epoch();
  const endpoint old_format_ahead = ipv4_endpoint( 0x0a000000, 2001 );
  const endpoint learned_ahead = ipv4_endpoint( 0x0a000001, 2001 );
  const endpoint seen_in_the_past = ipv4_endpoint( 0x0a000002, 2001 );
  fc::variants records;
  {
    fc::mutable_variant_object fields( fc::variant( heard_of( old_format_ahead, ahead ) ).get_object() );
    for( const char* added : { "source", "last_learned_time", "last_verified_time", "number_of_failed_dials_since_verified" } )
      fields.erase( added );
    records.emplace_back( fields );
  }
  potential_peer_record ahead_record = heard_of( learned_ahead, ahead );
  ahead_record.last_learned_time = fc::time_point_sec( ahead );
  records.emplace_back( ahead_record );
  records.emplace_back( heard_of( seen_in_the_past, 1500000 ) );
  fc::json::save_to_file( records, peers_file );

  const fc::time_point_sec oldest( 1 );
  const auto check_learned_times = [&]( peer_database& db )
  {
    BOOST_REQUIRE_EQUAL( db.size(), 3u );
    BOOST_CHECK( db.lookup_entry_for_endpoint( old_format_ahead )->last_learned_time == oldest );
    BOOST_CHECK( db.lookup_entry_for_endpoint( learned_ahead )->last_learned_time == oldest );
    BOOST_CHECK( db.lookup_entry_for_endpoint( seen_in_the_past )->last_learned_time == fc::time_point_sec( 1500000 ) );
  };
  {
    peer_database first_load;
    first_load.open( peers_file );
    check_learned_times( first_load );
    first_load.close();
  }
  // written back, the records now hold a last_seen_time no later than the first load
  wait_for_next_second();
  peer_database db;
  db.open( peers_file );
  check_learned_times( db );

  const uint32_t now = fc::time_point_sec( fc::time_point::now() ).sec_since_epoch();
  for( uint32_t i = 0; db.size() < bound; ++i )
    db.update_entry( heard_of( ipv4_endpoint( 0x0b000000 + i, 2001 ), now ) );
  db.update_entry( heard_of( ipv4_endpoint( 0x0c000000, 2001 ), now ) );
  db.update_entry( heard_of( ipv4_endpoint( 0x0c000001, 2001 ), now ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( old_format_ahead ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( learned_ahead ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( seen_in_the_past ) );
  db.close();
}

BOOST_AUTO_TEST_SUITE_END()
