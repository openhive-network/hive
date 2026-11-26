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

#include <chrono>
#include <fstream>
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

potential_peer_record answered( const endpoint& ep, uint32_t seen )
{
  potential_peer_record record( ep, fc::time_point_sec( seen ), graphene::net::last_connection_succeeded );
  record.number_of_successful_connection_attempts = 1;
  return record;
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

/// A peers.json larger than GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE is not parsed: the database starts empty, with a warning
BOOST_AUTO_TEST_CASE( oversized_file_is_skipped_with_a_warning )
{
  fc::temp_directory dir( hive::utilities::temp_directory_path() );
  const fc::path peers_file = dir.path() / "peers.json";
  {
    std::ofstream out( peers_file.string() );
    out << R"([{"endpoint":"192.168.1.10:2001","last_seen_time":"2026-01-01T00:00:00","last_connection_disposition":"never_attempted_to_connect","last_connection_attempt_time":"1970-01-01T00:00:00","number_of_successful_connection_attempts":0,"number_of_failed_connection_attempts":0})";
    out << std::string( GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE, ' ' ) << "]";
  }

  log_capture log;
  peer_database db;
  db.open( peers_file );

  BOOST_CHECK_EQUAL( db.size(), 0u );
  const auto warnings = log.messages_containing( "not reading peer database file" );
  BOOST_REQUIRE_EQUAL( warnings.size(), 1u );
  BOOST_CHECK( boost::algorithm::contains( warnings.front(), peers_file.generic_string() ) );
}

/// Past GRAPHENE_NET_MAX_PEERDB_SIZE records a new endpoint takes the place of the record seen least recently, never
/// that of an endpoint the eviction guard keeps, nor that of one that answered for one only heard of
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

  // with no place left that a record only heard of may take, it is not stored; one that answered takes the oldest
  // answering place (all seen at the same time, the first stored, which has the lowest address), and a kept one is
  // stored whatever the size
  for( const endpoint& ep : stored )
    if( !kept.count( ep ) && !answering.count( ep ) )
    {
      db.update_entry( answered( ep, 200000 ) );
      answering.insert( ep );
    }
  BOOST_REQUIRE_EQUAL( db.size(), size_t( bound ) );
  const endpoint dropped = ipv4_endpoint( 0x0c000000, 2001 );
  db.update_entry( heard_of( dropped, 300000 ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( dropped ) );
  const endpoint answering_newcomer = ipv4_endpoint( 0x0c000001, 2001 );
  db.update_entry( answered( answering_newcomer, 300000 ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( answering_newcomer ) );
  BOOST_CHECK_EQUAL( db.size(), size_t( bound ) );
  BOOST_CHECK( !db.lookup_entry_for_endpoint( *answering.begin() ) );
  const endpoint kept_newcomer = ipv4_endpoint( 0x0c000002, 2001 );
  kept.insert( kept_newcomer );
  db.update_entry( heard_of( kept_newcomer, 300000 ) );
  BOOST_CHECK( db.lookup_entry_for_endpoint( kept_newcomer ) );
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

BOOST_AUTO_TEST_SUITE_END()
