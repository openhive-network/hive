#ifdef IS_TEST_NET
#include <boost/test/unit_test.hpp>

#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/detail/state/account_object.hpp>
#include <hive/chain/detail/state/account_object_multiindex.hpp>
#include <hive/chain/detail/state/comment_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object.hpp>
#include <hive/chain/external_storage/rocksdb_format.hpp>
#include <hive/chain/external_storage/types.hpp>
#include <hive/chain/irreversible_block_data_fwd.hpp>
#include <hive/chain/util/decoded_types_data_storage.hpp>

#include <hive/plugins/chain/snapshot_load_marker.hpp>
#include <hive/plugins/state_snapshot/state_snapshot_plugin.hpp>

#include <chainbase/container_layout.hpp>

#include "../db_fixture/snapshots_fixture.hpp"
#include "../db_fixture/hived_fixture.hpp"

#include <fc/crypto/sha256.hpp>
#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>

#include <rocksdb/db.h>
#include <rocksdb/sst_file_reader.h>
#include <rocksdb/sst_file_writer.h>
#include <rocksdb/table.h>
#include <rocksdb/table_properties.h>

#include <algorithm>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string_view>
#include <tuple>

using namespace hive::chain;
using namespace hive::protocol;
using hive::plugins::chain::snapshot_load_marker;

namespace {

using manifest_column_families_t = std::map< std::string, ::rocksdb::ColumnFamilyHandle* >;

/// Opens the snapshot manifest for writing and passes it, with its column families by name, to `modify`.
void modify_snapshot_manifest( const fc::path& manifest_dir, const std::function< void( ::rocksdb::DB&, const manifest_column_families_t& ) >& modify )
{
  std::vector< std::string > cf_names;
  auto status = ::rocksdb::DB::ListColumnFamilies( ::rocksdb::DBOptions(), manifest_dir.string(), &cf_names );
  BOOST_REQUIRE( status.ok() );

  std::vector< ::rocksdb::ColumnFamilyDescriptor > cf_descriptors;
  for( const auto& name : cf_names )
    cf_descriptors.emplace_back( name, ::rocksdb::ColumnFamilyOptions() );

  std::vector< ::rocksdb::ColumnFamilyHandle* > cf_handles;
  std::unique_ptr< ::rocksdb::DB > manifest_db;
  status = ::rocksdb::DB::Open( ::rocksdb::Options(), manifest_dir.string(), cf_descriptors, &cf_handles, &manifest_db );
  BOOST_REQUIRE( status.ok() );

  manifest_column_families_t column_families;
  for( size_t i = 0; i < cf_names.size(); ++i )
    column_families[ cf_names[ i ] ] = cf_handles[ i ];

  modify( *manifest_db, column_families );

  for( auto* handle : cf_handles )
    BOOST_REQUIRE( manifest_db->DestroyColumnFamilyHandle( handle ).ok() );
  BOOST_REQUIRE( manifest_db->Close().ok() );
}

std::string get_manifest_entry( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families, const std::string& column_family, const std::string& key )
{
  BOOST_REQUIRE( column_families.count( column_family ) );
  std::string value;
  BOOST_REQUIRE( manifest_db.Get( ::rocksdb::ReadOptions(), column_families.at( column_family ), key, &value ).ok() );
  return value;
}

void put_manifest_entry( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families, const std::string& column_family, const std::string& key, const std::string& value )
{
  BOOST_REQUIRE( column_families.count( column_family ) );
  BOOST_REQUIRE( manifest_db.Put( ::rocksdb::WriteOptions(), column_families.at( column_family ), key, value ).ok() );
}

/// Changes the memory layout checksum of one type in the state definitions stored in the snapshot manifest; returns the name of that type.
std::string alter_state_definitions_in_snapshot( const fc::path& manifest_dir )
{
  std::string type_name;
  modify_snapshot_manifest( manifest_dir, [&]( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families )
  {
    const std::string state_definitions = get_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_DEFINITIONS_DATA" );

    fc::variants types = fc::json::from_string( state_definitions, fc::json::format_validation_mode::full ).get_array();
    BOOST_REQUIRE( !types.empty() );
    fc::mutable_variant_object altered_type( types.front().get_object() );
    type_name = altered_type[ "name" ].as_string();
    altered_type[ "checksum" ] = altered_type[ "checksum" ].as_string() + "0";
    types.front() = fc::variant( altered_type );

    put_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_DEFINITIONS_DATA", fc::json::to_string( types ) );
  } );
  return type_name;
}

/// Changes the type of the first member of one struct in the state serialization stored in the snapshot manifest; returns the names of that struct and member.
std::pair< std::string, std::string > alter_state_serialization_in_snapshot( const fc::path& manifest_dir )
{
  std::pair< std::string, std::string > altered;
  modify_snapshot_manifest( manifest_dir, [&]( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families )
  {
    const std::string state_serialization = get_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_SERIALIZATION_DATA" );

    auto types = fc::json::from_string( state_serialization, fc::json::format_validation_mode::full ).as< std::vector< util::serialized_type_data > >();
    auto type_it = std::find_if( types.begin(), types.end(), []( const util::serialized_type_data& type ) { return type.kind == "struct" && !type.entries.empty(); } );
    BOOST_REQUIRE( type_it != types.end() );
    type_it->entries.front().value += "_altered";
    altered = { type_it->name, type_it->entries.front().name };

    put_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_SERIALIZATION_DATA", fc::json::to_string( types ) );
  } );
  return altered;
}

/// Turns the snapshot into one of the format preceding serialization descriptors (memory layout definitions only).
void make_layout_only_snapshot( const fc::path& manifest_dir )
{
  modify_snapshot_manifest( manifest_dir, [&]( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families )
  {
    put_manifest_entry( manifest_db, column_families, "IRREVERSIBLE_STATE", "SNAPSHOT_VERSION", "2.3" );
    BOOST_REQUIRE( manifest_db.Delete( ::rocksdb::WriteOptions(), column_families.at( "STATE_DEFINITIONS_DATA" ), "STATE_SERIALIZATION_DATA" ).ok() );
  } );
}

void set_state_serialization_descriptor_version_in_snapshot( const fc::path& manifest_dir, const std::string& version )
{
  modify_snapshot_manifest( manifest_dir, [&]( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families )
  {
    put_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_SERIALIZATION_DESCRIPTOR_VERSION", version );
  } );
}

/// Position of a template value argument spelled as by a demangler - with a literal suffix (`33ul') or a cast (`(char)1'), npos if there is none.
size_t find_demangler_spelling( const std::string& names )
{
  for( size_t pos = 0; pos < names.size(); ++pos )
  {
    if( names[ pos ] == '(' )
      return pos;
    if( names[ pos ] < '0' || names[ pos ] > '9' )
      continue;

    size_t end = pos + 1;
    while( end < names.size() && std::string_view( "uUlL" ).find( names[ end ] ) != std::string_view::npos )
      ++end;
    if( end > pos + 1 && end < names.size() && ( names[ end ] == ',' || names[ end ] == '>' ) )
      return pos;
  }
  return std::string::npos;
}

std::string read_state_serialization_from_snapshot( const fc::path& manifest_dir )
{
  std::string state_serialization;
  modify_snapshot_manifest( manifest_dir, [&]( ::rocksdb::DB& manifest_db, const manifest_column_families_t& column_families )
  {
    state_serialization = get_manifest_entry( manifest_db, column_families, "STATE_DEFINITIONS_DATA", "STATE_SERIALIZATION_DATA" );
  } );
  return state_serialization;
}

/// compression_name table property of an SST file written with Snappy: from format_version 7 it
/// names the compression manager and, in hex, the compression types its blocks are stored with -
/// Snappy, or none when no block compressed well enough to be stored compressed.
const std::string SNAPPY_COMPRESSION_NAME = "BuiltinV2;01;";
const std::string NOTHING_COMPRESSED_NAME = "BuiltinV2;;";

/// Orders the keys of index dumps as the state_snapshot plugin writes them (object ids).
PrimitiveTypeComparatorImpl< size_t > index_dump_comparator;

/// SST files the snapshot holds the indices in (its manifest database and the external data backups aside).
std::vector< fc::path > index_dump_files( const fc::path& snapshot_dir )
{
  std::vector< fc::path > files;
  for( fc::recursive_directory_iterator it( snapshot_dir ), end; it != end; ++it )
  {
    const std::string file = ( *it ).string();
    if( fc::is_regular_file( *it ) && fc::path( file ).extension().string() == ".sst" &&
      file.find( "/snapshot-manifest/" ) == std::string::npos && file.find( "/ext_data/" ) == std::string::npos )
      files.emplace_back( file );
  }
  return files;
}

::rocksdb::Options index_dump_options()
{
  ::rocksdb::Options options;
  options.comparator = &index_dump_comparator;
  return options;
}

std::shared_ptr< const ::rocksdb::TableProperties > read_table_properties( const fc::path& file )
{
  ::rocksdb::SstFileReader reader( index_dump_options() );
  BOOST_REQUIRE_MESSAGE( reader.Open( file.string() ).ok(), "cannot open " << file.string() );
  return reader.GetTableProperties();
}

/// Options of the SST files hived wrote before it moved to ROCKSDB_FORMAT_VERSION.
void apply_format_6( ::rocksdb::ColumnFamilyOptions& options )
{
  ::rocksdb::BlockBasedTableOptions table_options;
  table_options.format_version = 6;
  options.table_factory.reset( ::rocksdb::NewBlockBasedTableFactory( table_options ) );
  options.compression = ::rocksdb::kSnappyCompression;
}

/// Rewrites every SST file of the snapshot (index dumps and manifest database) with format_version 6,
/// as a build before ROCKSDB_FORMAT_VERSION 7 wrote it.
void rewrite_snapshot_in_format_6( const fc::path& snapshot_dir )
{
  for( const fc::path& file : index_dump_files( snapshot_dir ) )
  {
    ::rocksdb::SstFileReader reader( index_dump_options() );
    BOOST_REQUIRE( reader.Open( file.string() ).ok() );
    ::rocksdb::Options writer_options = index_dump_options();
    apply_format_6( writer_options );
    const fc::path rewritten( file.string() + ".format6" );
    ::rocksdb::SstFileWriter writer( ::rocksdb::EnvOptions(), writer_options );
    BOOST_REQUIRE( writer.Open( rewritten.string() ).ok() );
    std::unique_ptr< ::rocksdb::Iterator > it( reader.NewIterator( ::rocksdb::ReadOptions() ) );
    for( it->SeekToFirst(); it->Valid(); it->Next() )
      BOOST_REQUIRE( writer.Put( it->key(), it->value() ).ok() );
    BOOST_REQUIRE( it->status().ok() );
    BOOST_REQUIRE( writer.Finish().ok() );
    fc::rename( rewritten, file );
    BOOST_REQUIRE_EQUAL( read_table_properties( file )->format_version, 6u );
  }

  const fc::path manifest_dir = snapshot_dir / "snapshot-manifest";
  std::vector< std::string > cf_names;
  BOOST_REQUIRE( ::rocksdb::DB::ListColumnFamilies( ::rocksdb::DBOptions(), manifest_dir.string(), &cf_names ).ok() );
  std::vector< ::rocksdb::ColumnFamilyDescriptor > cf_descriptors;
  for( const auto& name : cf_names )
  {
    cf_descriptors.emplace_back( name, ::rocksdb::ColumnFamilyOptions() );
    apply_format_6( cf_descriptors.back().options );
  }
  std::vector< ::rocksdb::ColumnFamilyHandle* > cf_handles;
  std::unique_ptr< ::rocksdb::DB > manifest_db;
  BOOST_REQUIRE( ::rocksdb::DB::Open( ::rocksdb::Options(), manifest_dir.string(), cf_descriptors, &cf_handles, &manifest_db ).ok() );
  ::rocksdb::CompactRangeOptions compact_options;
  compact_options.bottommost_level_compaction = ::rocksdb::BottommostLevelCompaction::kForce;
  for( auto* cf_handle : cf_handles )
  {
    BOOST_REQUIRE( manifest_db->Flush( ::rocksdb::FlushOptions(), cf_handle ).ok() );
    BOOST_REQUIRE( manifest_db->CompactRange( compact_options, cf_handle, nullptr, nullptr ).ok() );
    ::rocksdb::TablePropertiesCollection tables;
    BOOST_REQUIRE( manifest_db->GetPropertiesOfAllTables( cf_handle, &tables ).ok() );
    for( const auto& [ file, properties ] : tables )
      BOOST_REQUIRE_MESSAGE( properties->format_version == 6u, file << " has format_version " << properties->format_version );
  }
  for( auto* cf_handle : cf_handles )
    BOOST_REQUIRE( manifest_db->DestroyColumnFamilyHandle( cf_handle ).ok() );
  BOOST_REQUIRE( manifest_db->Close().ok() );
}

/// Starts the node with all witnesses and produces enough blocks to make some of them irreversible, so they reach the block log (replayed after a snapshot load).
void start_node_with_all_witnesses( snapshots_fixture& fixture )
{
  fixture.postponed_init();
  fixture.generate_block();
  fixture.db()->set_hardfork( 24 );
  fixture.generate_block();

  for( int i = HIVE_NUM_INIT_MINERS; i < HIVE_MAX_WITNESSES; i++ )
  {
    fixture.account_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), fixture.init_account_pub_key );
    fixture.fund( HIVE_INIT_MINER_NAME + fc::to_string( i ), HIVE_MIN_PRODUCER_REWARD );
    fixture.witness_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), fixture.init_account_priv_key, "foo.bar", fixture.init_account_pub_key, HIVE_MIN_PRODUCER_REWARD );
  }
  fixture.validate_database();
  // produces blocks until the feed is updated, by which time the block log holds many irreversible blocks
  fixture.set_price_feed( HBD_price( 1000, 1000 ) );
  fixture.generate_block();
}

/// Hashes of all files in the state directory (shared memory file, comment archive, block log), keyed by path.
std::map< std::string, fc::sha256 > hash_state_files( const fc::path& state_dir )
{
  BOOST_REQUIRE( fc::exists( state_dir / "shared_memory.bin" ) );
  BOOST_REQUIRE( fc::exists( state_dir / "comments-rocksdb-storage" ) );

  std::map< std::string, fc::sha256 > hashes;
  for( fc::recursive_directory_iterator it( state_dir ), end; it != end; ++it )
  {
    if( !fc::is_regular_file( *it ) )
      continue;
    std::ifstream file( ( *it ).string(), std::ios::binary );
    BOOST_REQUIRE( file.good() );
    const std::string content( ( std::istreambuf_iterator< char >( file ) ), std::istreambuf_iterator< char >() );
    hashes[ ( *it ).string() ] = fc::sha256::hash( content );
  }
  return hashes;
}

const hived_fixture::config_line_t load_snapshot_if_no_state{ "load-snapshot-if-no-state", { "snap" } };

fc::path state_dir()
{
  return hive::utilities::temp_directory_path() / "blockchain";
}

std::optional< snapshot_load_marker::pending_load > read_snapshot_load_marker()
{
  return snapshot_load_marker( state_dir() ).read();
}

/// Restarts the node with the state_snapshot plugin reading snapshots from `snapshot_root_dir`, and with the given options.
void restart_with_snapshot_plugin( snapshots_fixture& fixture, const std::string& snapshot_root_dir, hived_fixture::config_arg_override_t options )
{
  fixture.reset_fixture( false );
  options.push_back( hived_fixture::config_line_t( { "plugin", { "state_snapshot" } } ) );
  options.push_back( hived_fixture::config_line_t( { "snapshot-root-dir", { snapshot_root_dir } } ) );
  hive::plugins::state_snapshot::state_snapshot_plugin* plugin = nullptr;
  fixture.postponed_init( options, &plugin );
}

/// Restarts the node without any load option and returns its head block, which is then also the head of the block log.
uint32_t restart_and_get_head_block_num( snapshots_fixture& fixture )
{
  fixture.reset_fixture( false );
  fixture.postponed_init();
  return fixture.db()->head_block_num();
}

/// Checks that `start` throws an fc::exception whose details contain all `fragments`, and that hived takes it for a refusal a restart cannot fix.
void check_startup_refused( snapshots_fixture& fixture, const std::function< void() >& start, const std::vector< std::string >& fragments )
{
  BOOST_CHECK_EXCEPTION( start(), fc::exception, [&]( const fc::exception& e )
  {
    const std::string details = e.to_detail_string();
    return std::all_of( fragments.begin(), fragments.end(), [&]( const std::string& fragment ) { return details.find( fragment ) != std::string::npos; } );
  } );
  BOOST_CHECK( fixture.get_chain_plugin().startup_refused() );
}

/// Hash values a hashed index's hasher gives the keys, which decide the buckets the keys are placed in.
template< typename Hasher, typename Keys >
std::vector< size_t > hashes_of( const Hasher& hasher, const Keys& keys )
{
  std::vector< size_t > hashes;
  for( const auto& key : keys )
    hashes.push_back( hasher( key ) );
  return hashes;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE( snapshots_tests, snapshots_fixture )

BOOST_AUTO_TEST_CASE( additional_allocation_after_snapshot_load )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: additional_allocation_after_snapshot_load" );

    clear_snapshot("additional_allocation_after_snapshot_load");
    {
      postponed_init(
        {
          hived_fixture::config_line_t({ "shared-file-size",
            { std::to_string(1024 * 1024 * hived_fixture::shared_file_size_small) } }
          )
        }
      );

      generate_block();
      db()->set_hardfork( 24 );
      generate_block();

      // Fill up the rest of the required miners
      for( int i = HIVE_NUM_INIT_MINERS; i < HIVE_MAX_WITNESSES; i++ )
      {
        account_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), init_account_pub_key );
        fund( HIVE_INIT_MINER_NAME + fc::to_string( i ), HIVE_MIN_PRODUCER_REWARD );
        witness_create( HIVE_INIT_MINER_NAME + fc::to_string( i ), init_account_priv_key, "foo.bar", init_account_pub_key, HIVE_MIN_PRODUCER_REWARD );
      }
      validate_database();
      set_price_feed( HBD_price( 1000, 1000 ) );

      generate_block();

      const auto& index = db()->get_index<account_index>();
      const size_t initial_allocations = index.get_item_additional_allocation();

      ACTOR( NO_VESTING, alice );
      generate_block();
      ISSUE_FUNDS( "alice", HIVE_asset( 100'000'000 ) );
      BOOST_REQUIRE( compare_delayed_vote_count("alice", {}) );
      BOOST_REQUIRE_EQUAL(index.get_item_additional_allocation(), initial_allocations);

      vest( "alice", "alice", HIVE_asset( 100'000 ), alice_private_key );
      generate_block();
      BOOST_CHECK( compare_delayed_vote_count("alice", { static_cast<uint64_t>(get_vesting( "alice" ).amount.value) }) );
      BOOST_CHECK_GT(index.get_item_additional_allocation(), initial_allocations);
    }
    {
      dump_snapshot("additional_allocation_after_snapshot_load");

      generate_block();
      db()->set_hardfork( 24 );
      generate_block();
    }
    {
      load_snapshot("additional_allocation_after_snapshot_load");

      generate_block();
      db()->set_hardfork( 24 );
      generate_block();

      const auto& index = db()->get_index<account_index>();
      BOOST_REQUIRE_GT(index.get_item_additional_allocation(), 0);
    }

  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( refused_snapshot_load_keeps_state )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: refused_snapshot_load_keeps_state" );

    const std::string snapshot_root_dir = "refused_snapshot_load_keeps_state";
    clear_snapshot( snapshot_root_dir );

    postponed_init();
    for( int i = 0; i < 5; ++i )
      generate_block();

    dump_snapshot( snapshot_root_dir );
    for( int i = 0; i < 3; ++i )
      generate_block();

    const fc::path data_dir = hive::utilities::temp_directory_path();
    const auto [ altered_type, altered_member ] =
      alter_state_serialization_in_snapshot( data_dir / snapshot_root_dir / "snap" / "snapshot-manifest" );

    // closes the node, so its state files are complete
    reset_fixture( false );

    const fc::path state_dir = data_dir / "blockchain";
    const auto state_files_before = hash_state_files( state_dir );

    const auto names_altered_member = [ &altered_type = altered_type, &altered_member = altered_member ]( const shm_state_definitions_mismatch_exception& e )
    {
      const std::string details = e.to_detail_string();
      return details.find( "Type: " + altered_type + " is serialized differently" ) != std::string::npos &&
             details.find( "`" + altered_member + ": " ) != std::string::npos;
    };
    BOOST_CHECK_EXCEPTION( load_snapshot( snapshot_root_dir ), shm_state_definitions_mismatch_exception, names_altered_member );
    reset_fixture( false );

    BOOST_REQUIRE( state_files_before == hash_state_files( state_dir ) );

    // a state recreated with the snapshot's definitions would fail to open
    BOOST_REQUIRE_NO_THROW( postponed_init() );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( snapshot_load_ignores_memory_layout )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: snapshot_load_ignores_memory_layout" );

    const std::string snapshot_root_dir = "snapshot_load_ignores_memory_layout";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t head_block_num = db()->head_block_num();

    // as if the snapshot came from a build whose memory layout of some type differs, e.g. because of other Boost version
    const fc::path data_dir = hive::utilities::temp_directory_path();
    alter_state_definitions_in_snapshot( data_dir / snapshot_root_dir / "snap" / "snapshot-manifest" );

    BOOST_REQUIRE_NO_THROW( load_snapshot( snapshot_root_dir ) );
    BOOST_REQUIRE_GE( db()->head_block_num(), head_block_num );

    // the loaded state is stamped with definitions of this binary, so it opens with the strict memory layout check
    reset_fixture( false );
    BOOST_REQUIRE_NO_THROW( postponed_init() );
    BOOST_REQUIRE_GE( db()->head_block_num(), head_block_num );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( account_lookup_by_name_after_snapshot_load )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: account_lookup_by_name_after_snapshot_load" );

    const std::string snapshot_root_dir = "account_lookup_by_name_after_snapshot_load";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    // names out of name order, so the ordered index has to sort them
    const std::vector< std::string > created_names{ "zed", "bob", "mallory", "alice", "carol123456789ab" };
    for( const auto& name : created_names )
      account_create( name, init_account_pub_key );
    const uint32_t creation_block_num = db()->head_block_num() + 1;
    // the dump restarts the node, which drops reversible blocks, so the accounts have to become irreversible first
    while( db()->get_last_irreversible_block_num() < creation_block_num )
      generate_block();

    dump_snapshot( snapshot_root_dir );

    std::map< std::string, account_id_type > ids_by_name;
    for( const auto& account : db()->get_index< account_index, by_name >() )
      ids_by_name.emplace( account.get_name(), account.get_id() );
    for( const auto& name : created_names )
      BOOST_REQUIRE( ids_by_name.count( name ) );
    const std::vector< account_name_type > names( created_names.begin(), created_names.end() );
    const account_name_hash hash_before_load = db()->get_index< account_index, by_name_hash >().hash_function();

    load_snapshot( snapshot_root_dir );

    const auto& by_name_idx = db()->get_index< account_index, by_name >();
    const auto& by_name_hash_idx = db()->get_index< account_index, by_name_hash >();
    BOOST_REQUIRE_EQUAL( by_name_hash_idx.size(), by_name_idx.size() );
    // the loaded state is built in new indexes, seeded anew, so the same names land in other buckets
    const account_name_hash hash_after_load = by_name_hash_idx.hash_function();
    BOOST_REQUIRE( hashes_of( hash_before_load, names ) != hashes_of( hash_after_load, names ) );
    for( const auto& [ name, id ] : ids_by_name )
    {
      const account_object* account = db()->find_account( name );
      BOOST_REQUIRE( account != nullptr );
      BOOST_REQUIRE( account->get_id() == id );
    }
    BOOST_REQUIRE( db()->find_account( "nobody" ) == nullptr );

    // name order of the ordered index, which list_accounts iterates
    std::vector< std::string > names_in_index_order;
    for( const auto& account : by_name_idx )
      names_in_index_order.emplace_back( account.get_name() );
    BOOST_REQUIRE( std::is_sorted( names_in_index_order.begin(), names_in_index_order.end() ) );
    BOOST_REQUIRE_EQUAL( names_in_index_order.size(), ids_by_name.size() );

    generate_block();

    // the seed is kept with the index in shared memory, so a reopened state places names as before and finds them
    reset_fixture( false );
    postponed_init();
    BOOST_REQUIRE( hashes_of( hash_after_load, names ) ==
      hashes_of( db()->get_index< account_index, by_name_hash >().hash_function(), names ) );
    for( const auto& [ name, id ] : ids_by_name )
    {
      const account_object* account = db()->find_account( name );
      BOOST_REQUIRE( account != nullptr );
      BOOST_REQUIRE( account->get_id() == id );
    }
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( comment_and_witness_lookup_after_snapshot_load )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: comment_and_witness_lookup_after_snapshot_load" );

    const std::string snapshot_root_dir = "comment_and_witness_lookup_after_snapshot_load";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    // one root post per author, because an author may only post one every 5 minutes
    const std::vector< std::pair< std::string, std::string > > posts{
      { HIVE_INIT_MINER_NAME, "zeta" }, { HIVE_INIT_MINER_NAME "1", "alpha" }, { HIVE_INIT_MINER_NAME "2", "mu" }, { HIVE_INIT_MINER_NAME "3", "zeta" } };
    for( const auto& [ author, permlink ] : posts )
      post_comment( author, permlink, "title", "body", "test", init_account_priv_key );
    const uint32_t creation_block_num = db()->head_block_num() + 1;
    // the dump restarts the node, which drops reversible blocks, so the comments have to become irreversible first
    while( db()->get_last_irreversible_block_num() < creation_block_num )
      generate_block();

    dump_snapshot( snapshot_root_dir );

    std::map< std::pair< account_id_type, std::string >, comment_id_type > comment_ids;
    for( const auto& [ author, permlink ] : posts )
    {
      const account_id_type author_id = db()->get_account( author ).get_id();
      comment_ids.emplace( std::make_pair( author_id, permlink ), db()->get_comment( author_id, permlink )->get_id() );
    }
    BOOST_REQUIRE_EQUAL( comment_ids.size(), posts.size() );
    std::map< std::string, witness_id_type > witness_ids;
    for( const auto& witness : db()->get_index< witness_index, by_name >() )
      witness_ids.emplace( witness.owner, witness.get_id() );
    BOOST_REQUIRE_EQUAL( witness_ids.size(), size_t( HIVE_MAX_WITNESSES ) );

    std::vector< comment_object::author_and_permlink_hash_type > permlink_keys;
    for( const auto& [ key, id ] : comment_ids )
      permlink_keys.emplace_back( comment_object::compute_author_and_permlink_hash( key.first, key.second ) );
    std::vector< account_name_type > witness_names;
    for( const auto& [ name, id ] : witness_ids )
      witness_names.emplace_back( name );
    const author_and_permlink_hash_hasher permlink_hash_before_load = db()->get_index< comment_index, by_permlink >().hash_function();
    const account_name_hash witness_hash_before_load = db()->get_index< witness_index, by_name_hash >().hash_function();

    load_snapshot( snapshot_root_dir );

    // the loaded state is built in new indexes, seeded anew, so the same keys land in other buckets
    const author_and_permlink_hash_hasher permlink_hash_after_load = db()->get_index< comment_index, by_permlink >().hash_function();
    const account_name_hash witness_hash_after_load = db()->get_index< witness_index, by_name_hash >().hash_function();
    BOOST_REQUIRE( hashes_of( permlink_hash_before_load, permlink_keys ) != hashes_of( permlink_hash_after_load, permlink_keys ) );
    BOOST_REQUIRE( hashes_of( witness_hash_before_load, witness_names ) != hashes_of( witness_hash_after_load, witness_names ) );

    for( const auto& [ key, id ] : comment_ids )
    {
      const auto& [ author_id, permlink ] = key;
      const comment_object* comment = db()->find< comment_object, by_permlink >(
        comment_object::compute_author_and_permlink_hash( author_id, permlink ) );
      BOOST_REQUIRE( comment != nullptr );
      BOOST_REQUIRE( comment->get_id() == id );
      BOOST_REQUIRE( db()->get_comment( author_id, permlink ).get() == comment );
    }
    // the author of "alpha" did not write "mu"
    BOOST_REQUIRE( !db()->find_comment( account_name_type( HIVE_INIT_MINER_NAME "1" ), std::string( "mu" ) ) );

    const auto& witness_by_name_idx = db()->get_index< witness_index, by_name >();
    const auto& witness_by_name_hash_idx = db()->get_index< witness_index, by_name_hash >();
    BOOST_REQUIRE_EQUAL( witness_by_name_hash_idx.size(), witness_by_name_idx.size() );
    for( const auto& [ name, id ] : witness_ids )
    {
      const witness_object* witness = db()->find_witness( name );
      BOOST_REQUIRE( witness != nullptr );
      BOOST_REQUIRE( witness->get_id() == id );
    }
    BOOST_REQUIRE( db()->find_witness( "nobody" ) == nullptr );

    // the node keeps producing blocks on the loaded state
    generate_block();

    // the seeds are kept with the indexes in shared memory, so a reopened state places keys as before and finds them
    reset_fixture( false );
    postponed_init();
    BOOST_REQUIRE( hashes_of( permlink_hash_after_load, permlink_keys ) ==
      hashes_of( db()->get_index< comment_index, by_permlink >().hash_function(), permlink_keys ) );
    BOOST_REQUIRE( hashes_of( witness_hash_after_load, witness_names ) ==
      hashes_of( db()->get_index< witness_index, by_name_hash >().hash_function(), witness_names ) );
    for( const auto& [ key, id ] : comment_ids )
    {
      const comment_object* comment = db()->find< comment_object, by_permlink >(
        comment_object::compute_author_and_permlink_hash( key.first, key.second ) );
      BOOST_REQUIRE( comment != nullptr );
      BOOST_REQUIRE( comment->get_id() == id );
    }
    for( const auto& [ name, id ] : witness_ids )
    {
      const witness_object* witness = db()->find_witness( name );
      BOOST_REQUIRE( witness != nullptr );
      BOOST_REQUIRE( witness->get_id() == id );
    }
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( comment_votes_without_an_ordered_by_id_index_round_trip_through_a_snapshot )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: comment_votes_without_an_ordered_by_id_index_round_trip_through_a_snapshot" );

    const std::string snapshot_root_dir = "comment_votes_without_an_ordered_by_id_index_round_trip_through_a_snapshot";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    ACTORS( DEFAULT_VESTING, (alice)(bob)(carol) );
    generate_block();
    post_comment( "alice", "first", "title", "body", "test", alice_private_key );
    post_comment( "bob", "second", "title", "body", "test", bob_private_key );
    generate_block();
    // votes alternate between the posts, so id order differs from the (comment, voter) order of the container
    const std::vector< std::tuple< std::string, std::string, std::string, fc::ecc::private_key > > votes{
      { "bob", "second", "carol", carol_private_key }, { "alice", "first", "carol", carol_private_key },
      { "bob", "second", "alice", alice_private_key }, { "alice", "first", "bob", bob_private_key },
      { "bob", "second", "bob", bob_private_key }, { "alice", "first", "alice", alice_private_key } };
    for( const auto& [ author, permlink, voter, key ] : votes )
    {
      vote( author, permlink, voter, HIVE_100_PERCENT, key );
      generate_block();
    }
    const uint32_t creation_block_num = db()->head_block_num();
    // the dump restarts the node, which drops reversible blocks, so the votes have to become irreversible first
    while( db()->get_last_irreversible_block_num() < creation_block_num )
      generate_block();

    using vote_fields = std::tuple< size_t, comment_id_type, account_id_type, uint64_t, int64_t, int16_t, fc::time_point_sec >;
    const auto votes_in_id_order = [this]()
    {
      std::vector< vote_fields > fields;
      for( const comment_vote_object& v : db()->get_index< comment_vote_index >().objects_by_id() )
        fields.emplace_back( v.get_id(), v.get_comment(), v.get_voter(), v.get_weight(), v.get_rshares(), v.get_vote_percent(), v.get_last_update() );
      return fields;
    };
    const std::vector< vote_fields > votes_before_dump = votes_in_id_order();
    BOOST_REQUIRE_EQUAL( votes_before_dump.size(), votes.size() );
    BOOST_REQUIRE( std::is_sorted( votes_before_dump.begin(), votes_before_dump.end(),
      []( const vote_fields& a, const vote_fields& b ) { return std::get< 0 >( a ) < std::get< 0 >( b ); } ) );
    std::vector< size_t > ids_in_container_order;
    for( const comment_vote_object& v : db()->get_index< comment_vote_index >().indices() )
      ids_in_container_order.push_back( v.get_id() );
    BOOST_REQUIRE( !std::is_sorted( ids_in_container_order.begin(), ids_in_container_order.end() ) );
    const auto next_vote_id = db()->get_index< comment_vote_index >().get_next_id();

    dump_snapshot( snapshot_root_dir );
    load_snapshot( snapshot_root_dir );

    BOOST_REQUIRE( votes_in_id_order() == votes_before_dump );
    BOOST_REQUIRE( db()->get_index< comment_vote_index >().get_next_id() == next_vote_id );
    for( const auto& fields : votes_before_dump )
    {
      const comment_vote_object* v = db()->find< comment_vote_object >( comment_vote_object::id_type( std::get< 0 >( fields ) ) );
      BOOST_REQUIRE( v != nullptr );
      const auto& by_comment_voter_idx = db()->get_index< comment_vote_index, by_comment_voter >();
      BOOST_REQUIRE( &*by_comment_voter_idx.find( boost::make_tuple( std::get< 1 >( fields ), std::get< 2 >( fields ) ) ) == v );
    }

    // a vote cast on the loaded state takes the next id
    ACTORS( DEFAULT_VESTING, (dave) );
    generate_block();
    vote( "alice", "first", "dave", HIVE_100_PERCENT, dave_private_key );
    const comment_vote_object* new_vote = db()->find< comment_vote_object >( comment_vote_object::id_type( next_vote_id ) );
    BOOST_REQUIRE( new_vote != nullptr );
    BOOST_REQUIRE( new_vote->get_voter() == db()->get_account( "dave" ).get_id() );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( layout_only_snapshot_is_checked_by_memory_layout )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: layout_only_snapshot_is_checked_by_memory_layout" );

    const std::string snapshot_root_dir = "layout_only_snapshot_is_checked_by_memory_layout";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t head_block_num = db()->head_block_num();

    const fc::path manifest_dir = hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" / "snapshot-manifest";
    make_layout_only_snapshot( manifest_dir );

    BOOST_REQUIRE_NO_THROW( load_snapshot( snapshot_root_dir ) );
    BOOST_REQUIRE_GE( db()->head_block_num(), head_block_num );

    const std::string altered_type = alter_state_definitions_in_snapshot( manifest_dir );
    BOOST_CHECK_EXCEPTION( load_snapshot( snapshot_root_dir ), shm_state_definitions_mismatch_exception,
      [&]( const shm_state_definitions_mismatch_exception& e )
      {
        return e.to_detail_string().find( altered_type ) != std::string::npos;
      } );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( snapshot_is_written_in_current_on_disk_format )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: snapshot_is_written_in_current_on_disk_format" );

    const std::string snapshot_root_dir = "snapshot_is_written_in_current_on_disk_format";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t head_block_num = db()->head_block_num();

    const auto files = index_dump_files( hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" );
    BOOST_REQUIRE( !files.empty() );
    size_t snappy_compressed = 0;
    for( const fc::path& file : files )
    {
      const auto properties = read_table_properties( file );
      BOOST_CHECK_MESSAGE( properties->format_version == ROCKSDB_FORMAT_VERSION,
        file.string() << " has format_version " << properties->format_version );
      BOOST_CHECK_MESSAGE( properties->compression_name == SNAPPY_COMPRESSION_NAME ||
        properties->compression_name == NOTHING_COMPRESSED_NAME,
        file.string() << " has compression " << properties->compression_name );
      if( properties->compression_name == SNAPPY_COMPRESSION_NAME )
        ++snappy_compressed;
    }
    BOOST_CHECK_GT( snappy_compressed, 0u );

    BOOST_REQUIRE_NO_THROW( load_snapshot( snapshot_root_dir ) );
    BOOST_REQUIRE_GE( db()->head_block_num(), head_block_num );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( snapshot_written_in_format_6_loads )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: snapshot_written_in_format_6_loads" );

    const std::string snapshot_root_dir = "snapshot_written_in_format_6_loads";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    std::map< std::string, account_id_type > ids_by_name;
    for( const auto& account : db()->get_index< account_index, by_name >() )
      ids_by_name.emplace( account.get_name(), account.get_id() );
    dump_snapshot( snapshot_root_dir );
    const uint32_t head_block_num = db()->head_block_num();

    rewrite_snapshot_in_format_6( hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" );

    BOOST_REQUIRE_NO_THROW( load_snapshot( snapshot_root_dir ) );
    BOOST_REQUIRE_GE( db()->head_block_num(), head_block_num );
    const auto& by_name_idx = db()->get_index< account_index, by_name >();
    BOOST_REQUIRE_EQUAL( by_name_idx.size(), ids_by_name.size() );
    for( const auto& [ name, id ] : ids_by_name )
    {
      const account_object* account = db()->find_account( name );
      BOOST_REQUIRE( account != nullptr );
      BOOST_REQUIRE( account->get_id() == id );
    }
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( snapshot_state_serialization_uses_canonical_names )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: snapshot_state_serialization_uses_canonical_names" );

    const std::string snapshot_root_dir = "snapshot_state_serialization_uses_canonical_names";
    clear_snapshot( snapshot_root_dir );

    postponed_init();
    generate_block();
    dump_snapshot( snapshot_root_dir );

    const std::string state_serialization =
      read_state_serialization_from_snapshot( hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" / "snapshot-manifest" );

    // nothing specific to Boost version, standard library, demangler or platform
    for( const char* fragment : { "allocator", "segment_manager", "std::less", "unsigned long", "long long", "__cxx11", " const", "long double" } )
      BOOST_CHECK_MESSAGE( state_serialization.find( fragment ) == std::string::npos, "State serialization contains: " << fragment );
    // template value arguments as spelled by a demangler: with literal suffixes (`33ul') or casts (`(char)1')
    const size_t demangler_spelling = find_demangler_spelling( state_serialization );
    BOOST_CHECK_MESSAGE( demangler_spelling == std::string::npos,
      "State serialization contains: " << state_serialization.substr( demangler_spelling == std::string::npos ? 0 : demangler_spelling, 20 ) );

    const auto types = fc::json::from_string( state_serialization, fc::json::format_validation_mode::full ).as< std::vector< util::serialized_type_data > >();
    const auto feed_history = std::find_if( types.begin(), types.end(),
      []( const util::serialized_type_data& type ) { return type.name == "hive::chain::feed_history_object"; } );
    BOOST_REQUIRE( feed_history != types.end() );
    BOOST_CHECK_EQUAL( feed_history->kind, "struct" );

    const auto price_history = std::find_if( feed_history->entries.begin(), feed_history->entries.end(),
      []( const util::serialized_type_data::entry& member ) { return member.name == "price_history"; } );
    BOOST_REQUIRE( price_history != feed_history->entries.end() );
    BOOST_CHECK_EQUAL( price_history->value, "boost::container::deque<" + util::canonical_type_name< HBD_price >() + ">" );
    BOOST_CHECK_EQUAL( util::canonical_type_name< HBD_price >(),
      "hive::protocol::tiny_price<" + std::to_string( HIVE_ASSET_NUM_HBD ) + ", " + std::to_string( HIVE_ASSET_NUM_HIVE ) + ">" );

    // leaf types are described by their encoding
    const auto feed_history_id = std::find_if( types.begin(), types.end(),
      []( const util::serialized_type_data& type ) { return type.name == "chainbase::oid<hive::chain::feed_history_object>"; } );
    BOOST_REQUIRE( feed_history_id != types.end() );
    BOOST_CHECK_EQUAL( feed_history_id->kind, "leaf" );
    const util::serialized_type_data::entries_vector_t id_encoding{ { "encoding", "uint32_t" } };
    BOOST_CHECK( feed_history_id->entries == id_encoding );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( snapshot_with_other_descriptor_version_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: snapshot_with_other_descriptor_version_is_refused" );

    const std::string snapshot_root_dir = "snapshot_with_other_descriptor_version_is_refused";
    clear_snapshot( snapshot_root_dir );

    postponed_init();
    generate_block();
    dump_snapshot( snapshot_root_dir );

    const std::string current_version = std::to_string( util::STATE_SERIALIZATION_DESCRIPTOR_VERSION );
    const std::string other_version = std::to_string( util::STATE_SERIALIZATION_DESCRIPTOR_VERSION + 1 );
    const fc::path manifest_dir = hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" / "snapshot-manifest";
    set_state_serialization_descriptor_version_in_snapshot( manifest_dir, other_version );
    // descriptors of other rules differ too - the version is compared before them
    alter_state_serialization_in_snapshot( manifest_dir );

    BOOST_CHECK_EXCEPTION( load_snapshot( snapshot_root_dir ), fc::assert_exception,
      [&]( const fc::assert_exception& e )
      {
        const std::string details = e.to_detail_string();
        return details.find( "State serialization descriptor version mismatch - snapshot describes its state with version " + other_version +
                             ", this build with version " + current_version ) != std::string::npos;
      } );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( load_snapshot_if_no_state_loads_only_without_state )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: load_snapshot_if_no_state_loads_only_without_state" );

    const std::string snapshot_root_dir = "load_snapshot_if_no_state_loads_only_without_state";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t snapshot_head_block_num = db()->head_block_num();
    // with all witnesses active blocks become irreversible, and reach the block log, about 15 blocks later
    generate_blocks( 2 * HIVE_MAX_WITNESSES );
    const uint32_t head_block_num = restart_and_get_head_block_num( *this );
    BOOST_REQUIRE_GT( head_block_num, snapshot_head_block_num );

    // a complete state is neither wiped nor replaced
    restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } );
    BOOST_CHECK( !db()->get_snapshot_loaded() );
    BOOST_CHECK_EQUAL( db()->head_block_num(), head_block_num );
    BOOST_CHECK( !read_snapshot_load_marker() );

    // without a state the snapshot is loaded, and the block log replayed forward to its head
    reset_fixture( false );
    BOOST_REQUIRE( fc::remove( state_dir() / "shared_memory.bin" ) );
    restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } );
    BOOST_CHECK( db()->get_snapshot_loaded() );
    BOOST_CHECK_EQUAL( db()->head_block_num(), head_block_num );
    BOOST_CHECK( !read_snapshot_load_marker() );

    // the snapshot is not even looked at when the state is complete
    clear_snapshot( snapshot_root_dir );
    restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } );
    BOOST_CHECK( !db()->get_snapshot_loaded() );
    BOOST_CHECK_EQUAL( db()->head_block_num(), head_block_num );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( interrupted_snapshot_load_is_loaded_again )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: interrupted_snapshot_load_is_loaded_again" );

    const std::string snapshot_root_dir = "interrupted_snapshot_load_is_loaded_again";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t head_block_num = restart_and_get_head_block_num( *this );
    reset_fixture( false );

    // as left by a load killed while its indices were being loaded
    snapshot_load_marker( state_dir() ).write( snapshot_load_marker::load_stage::loading, "snap" );

    const std::vector< hived_fixture::config_arg_override_t > starts_without_load =
      { {}, { hived_fixture::config_line_t( { "replay-blockchain", { "" } } ) } };
    for( const auto& options : starts_without_load )
    {
      reset_fixture( false );
      check_startup_refused( *this, [&]() { postponed_init( options ); },
        { "The load of snapshot `snap' did not complete", "--load-snapshot-if-no-state", "--force-replay" } );
      reset_fixture( false );
      BOOST_REQUIRE( read_snapshot_load_marker() );
    }

    restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } );
    BOOST_CHECK( db()->get_snapshot_loaded() );
    BOOST_CHECK_EQUAL( db()->head_block_num(), head_block_num );
    BOOST_CHECK( !read_snapshot_load_marker() );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( interrupted_replay_after_snapshot_load_is_resumed )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: interrupted_replay_after_snapshot_load_is_resumed" );

    const std::string snapshot_root_dir = "interrupted_replay_after_snapshot_load_is_resumed";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t snapshot_head_block_num = db()->head_block_num();
    // with all witnesses active blocks become irreversible, and reach the block log, about 15 blocks later
    generate_blocks( 2 * HIVE_MAX_WITNESSES );
    const uint32_t head_block_num = restart_and_get_head_block_num( *this );
    const uint32_t stop_block_num = snapshot_head_block_num + 2;
    BOOST_REQUIRE_GT( head_block_num, stop_block_num );

    reset_fixture( false );
    BOOST_REQUIRE( fc::remove( state_dir() / "shared_memory.bin" ) );
    restart_with_snapshot_plugin( *this, snapshot_root_dir,
      { load_snapshot_if_no_state, hived_fixture::config_line_t( { "stop-at-block", { std::to_string( stop_block_num ) } } ) } );
    BOOST_REQUIRE_EQUAL( db()->head_block_num(), stop_block_num );
    const auto marker = read_snapshot_load_marker();
    BOOST_REQUIRE( marker );
    BOOST_CHECK( marker->stage == snapshot_load_marker::load_stage::replaying );
    BOOST_CHECK_EQUAL( marker->snapshot, "snap" );

    // the replay is resumed, not the snapshot loaded again: it is gone
    clear_snapshot( snapshot_root_dir );
    restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } );
    BOOST_CHECK_EQUAL( db()->head_block_num(), head_block_num );
    BOOST_CHECK( !read_snapshot_load_marker() );

    // and a normal start finds a complete state
    BOOST_CHECK_EQUAL( restart_and_get_head_block_num( *this ), head_block_num );
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( startup_refusals_keep_state )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: startup_refusals_keep_state" );

    const std::string snapshot_root_dir = "startup_refusals_keep_state";
    clear_snapshot( snapshot_root_dir );

    start_node_with_all_witnesses( *this );
    dump_snapshot( snapshot_root_dir );
    const uint32_t snapshot_head_block_num = db()->head_block_num();
    generate_blocks( 2 * HIVE_MAX_WITNESSES );
    reset_fixture( false );
    const auto state_files_before = hash_state_files( state_dir() );

    for( const std::string rebuild_option : { "force-replay", "resync-blockchain" } )
    {
      check_startup_refused( *this,
        [&]() { restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state, hived_fixture::config_line_t( { rebuild_option, { "" } } ) } ); },
        { "--load-snapshot-if-no-state cannot be combined" } );
      reset_fixture( false );
      BOOST_REQUIRE( state_files_before == hash_state_files( state_dir() ) );
    }

    // a state behind the block log, as an interrupted replay after a load left it before the marker existed, is refused by throwing
    restart_with_snapshot_plugin( *this, snapshot_root_dir, { hived_fixture::config_line_t( { "load-snapshot", { "snap" } } ),
      hived_fixture::config_line_t( { "stop-at-block", { std::to_string( snapshot_head_block_num + 1 ) } } ) } );
    BOOST_REQUIRE_EQUAL( db()->head_block_num(), snapshot_head_block_num + 1 );
    reset_fixture( false );
    snapshot_load_marker( state_dir() ).clear();
    check_startup_refused( *this, [&]() { postponed_init(); }, { "Headblock and statefile are inconsistent" } );
    reset_fixture( false );

    // a snapshot refused by its checks is refused on every start, before anything is wiped
    alter_state_serialization_in_snapshot( hive::utilities::temp_directory_path() / snapshot_root_dir / "snap" / "snapshot-manifest" );
    snapshot_load_marker( state_dir() ).write( snapshot_load_marker::load_stage::loading, "snap" );
    const auto state_files_with_marker = hash_state_files( state_dir() );
    for( int i = 0; i < 2; ++i )
    {
      BOOST_CHECK_THROW( restart_with_snapshot_plugin( *this, snapshot_root_dir, { load_snapshot_if_no_state } ), shm_state_definitions_mismatch_exception );
      BOOST_CHECK( get_chain_plugin().startup_refused() );
      reset_fixture( false );
      BOOST_REQUIRE( state_files_with_marker == hash_state_files( state_dir() ) );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( unusable_snapshot_load_marker_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: unusable_snapshot_load_marker_is_refused" );

    start_node_with_all_witnesses( *this );
    reset_fixture( false );

    // a marker that cannot be read is named as such, not as the load of an unnamed snapshot
    {
      std::ofstream empty_marker( snapshot_load_marker( state_dir() ).path().string(), std::ios::trunc );
    }
    check_startup_refused( *this, [&]() { postponed_init(); },
      { std::string( snapshot_load_marker::FILE_NAME ) + ", which is empty or cannot be read, did not complete", "--force-replay" } );
    reset_fixture( false );

    // the replay owed after a load has no state to resume on: refused instead of replaying from genesis
    snapshot_load_marker( state_dir() ).write( snapshot_load_marker::load_stage::replaying, "snap" );
    BOOST_REQUIRE( fc::remove( state_dir() / "shared_memory.bin" ) );
    check_startup_refused( *this, [&]() { postponed_init(); },
      { "The load of snapshot `snap' was left to replay", "no state to resume it on", "--load-snapshot-if-no-state", "--force-replay" } );
    reset_fixture( false );
    BOOST_CHECK( !fc::exists( state_dir() / "shared_memory.bin" ) );
    const auto marker = read_snapshot_load_marker();
    BOOST_REQUIRE( marker );
    BOOST_CHECK( marker->stage == snapshot_load_marker::load_stage::replaying );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( state_without_container_layouts_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: state_without_container_layouts_is_refused" );

    postponed_init();
    generate_blocks( 3 );
    reset_fixture( false );

    // what a build that did not record container layouts leaves
    const std::string index_name = boost::core::demangle( typeid( account_object ).name() );
    {
      chainbase::database storage;
      storage.open( state_dir() );
      BOOST_REQUIRE( storage.get_segment_manager()->destroy< chainbase::container_layout >( ( index_name + "::layout" ).c_str() ) );
      storage.close();
    }
    const auto state_files_before = hash_state_files( state_dir() );

    // refused on every start, without touching the state, until it is rebuilt
    for( int i = 0; i < 2; ++i )
    {
      check_startup_refused( *this, [&]() { postponed_init(); },
        { "The layout of " + index_name + " is not recorded", "A replay (or a snapshot load) is needed" } );
      reset_fixture( false );
      BOOST_REQUIRE( state_files_before == hash_state_files( state_dir() ) );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( state_with_an_index_of_another_size_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: state_with_an_index_of_another_size_is_refused" );

    postponed_init();
    generate_blocks( 3 );
    reset_fixture( false );

    // What a build whose account index has other indexes leaves: the container really has another size. A typed find
    // asserts that the stored bytes are a multiple of the type's size, so with Boost asserts enabled (a Debug build)
    // this aborts unless the recorded layout is read before the index is looked up.
    using other_account_multi_index = multi_index_container< account_object,
      indexed_by< ordered_unique< tag< chainbase::by_id >, const_mem_fun< account_object, account_object::id_type, &account_object::get_id > > >,
      multi_index_allocator< account_object > >;
    using other_account_index = chainbase::generic_index< other_account_multi_index >;
    using running_account_index = chainbase::generic_index< account_index >;
    static_assert( sizeof( other_account_index ) % sizeof( running_account_index ) != 0 );
    const std::string index_name = boost::core::demangle( typeid( account_object ).name() );
    {
      chainbase::database storage;
      storage.open( state_dir() );
      auto& segment_manager = *storage.get_segment_manager();
      BOOST_REQUIRE( segment_manager.destroy< running_account_index >( index_name.c_str() ) );
      chainbase::record_container_layout< other_account_index, other_account_index::id_table_type >( segment_manager, index_name );
      segment_manager.construct< other_account_index >( index_name.c_str() )( other_account_multi_index::allocator_type( &segment_manager ) );
      storage.close();
    }

    check_startup_refused( *this, [&]() { postponed_init(); },
      { "The layout of " + index_name + " in `shared_memory_file` {sum of the sizes of the container and its members: " +
          std::to_string( sizeof( other_account_index ) + sizeof( other_account_index::id_table_type ) ),
        "differs from the one of the running build {sum of the sizes of the container and its members: " +
          std::to_string( sizeof( running_account_index ) + sizeof( running_account_index::id_table_type ) ) } );
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( interrupted_first_open_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: interrupted_first_open_is_refused" );

    postponed_init();
    reset_fixture( false );

    // What a first open interrupted after recording the layout of the account index, before constructing it, leaves.
    // The indexes added after it are stored here, but the refusal comes before any of them is looked up.
    const std::string index_name = boost::core::demangle( typeid( account_object ).name() );
    {
      chainbase::database storage;
      storage.open( state_dir() );
      BOOST_REQUIRE( storage.get_segment_manager()->destroy< chainbase::generic_index< account_index > >( index_name.c_str() ) );
      storage.close();
    }
    const auto state_files_before = hash_state_files( state_dir() );

    // refused on every start, without touching the state, until it is rebuilt
    for( int i = 0; i < 2; ++i )
    {
      check_startup_refused( *this, [&]() { postponed_init(); },
        { "The index " + index_name + " is not stored in `shared_memory_file`", "A replay (or a snapshot load) is needed" } );
      reset_fixture( false );
      BOOST_REQUIRE( state_files_before == hash_state_files( state_dir() ) );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( state_of_a_first_open_that_did_not_complete_is_refused )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: state_of_a_first_open_that_did_not_complete_is_refused" );

    postponed_init();
    reset_fixture( false );
    fc::remove_all( state_dir() );

    // What a first open killed while it creates the comment archive leaves of the archive: its column families are
    // created, but the store version is not written yet, so opening it again fails on a key it does not find.
    const fc::path archive_dir = state_dir() / "comments-rocksdb-storage";
    {
      fc::create_directories( archive_dir );
      ::rocksdb::Options options;
      options.create_if_missing = true;
      std::unique_ptr< ::rocksdb::DB > archive;
      BOOST_REQUIRE( ::rocksdb::DB::Open( options, archive_dir.string(), &archive ).ok() );
      ::rocksdb::ColumnFamilyOptions column_options;
      column_options.comparator = hive::chain::by_Hash_Comparator();
      ::rocksdb::ColumnFamilyHandle* column = nullptr;
      BOOST_REQUIRE( archive->CreateColumnFamily( column_options, "account_permlink_hash", &column ).ok() );
      BOOST_REQUIRE( archive->DestroyColumnFamilyHandle( column ).ok() );
      BOOST_REQUIRE( archive->Close().ok() );
    }

    // the first open of new state fails there, after the state is created, and is not taken for a refusal
    BOOST_CHECK_EXCEPTION( postponed_init(), fc::exception, []( const fc::exception& e )
    {
      return e.to_detail_string().find( "Data access failed: NotFound" ) != std::string::npos;
    } );
    BOOST_CHECK( !get_chain_plugin().startup_refused() );
    reset_fixture( false );
    const auto state_files_before = hash_state_files( state_dir() );

    // the state it left is refused on every start, before the archive is opened, without touching any file
    for( int i = 0; i < 2; ++i )
    {
      check_startup_refused( *this, [&]() { postponed_init(); },
        { "The state in `shared_memory_file` was not completely created: its first open did not complete (it was interrupted or failed)",
          "A replay (or a snapshot load) is needed" } );
      reset_fixture( false );
      BOOST_REQUIRE( state_files_before == hash_state_files( state_dir() ) );
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( read_only_storage_is_refused_in_use_and_leaves_state_untouched )
{
  try
  {
    BOOST_TEST_MESSAGE( "--- Testing: read_only_storage_is_refused_in_use_and_leaves_state_untouched" );

    start_node_with_all_witnesses( *this );
    const uint32_t last_irreversible_block_num = db()->get_last_irreversible_block_num();
    const auto open_read_only = []( chainbase::database& storage ) { storage.open( state_dir(), chainbase::database::read_only_storage ); };

    // the running node holds the state, so the reader is refused at once instead of waiting on the segment
    {
      chainbase::database reader;
      BOOST_CHECK_EXCEPTION( open_read_only( reader ), std::runtime_error, []( const std::runtime_error& e )
      {
        return std::string( e.what() ).find( "in use by another process" ) != std::string::npos;
      } );
    }

    reset_fixture( false );
    const auto state_files_before = hash_state_files( state_dir() );
    {
      chainbase::database reader;
      open_read_only( reader );
      const fc::variant details = fc::json::from_string( get_irreversible_block_details( reader ), fc::json::format_validation_mode::full );
      BOOST_CHECK_EQUAL( details[ "_irreversible_block_num" ].as< uint32_t >(), last_irreversible_block_num );
      reader.close();
    }
    BOOST_CHECK( state_files_before == hash_state_files( state_dir() ) );

    // the reader released the state, so a node takes it again
    reset_fixture( false );
    postponed_init();
    generate_block();
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_SUITE_END()
#endif
