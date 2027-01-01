#include <boost/test/unit_test.hpp>

#include <hive/protocol/hive_operations.hpp>

#include <fc/exception/exception.hpp>

#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace hive::protocol;

namespace {

const std::vector< size_t > deep_levels = { 100000, 2000000 };

std::string opening_brackets( size_t levels ) { return std::string( levels, '[' ); }

std::string nested_arrays( size_t levels ) { return std::string( levels, '[' ) + std::string( levels, ']' ); }

std::string nested_objects( size_t levels )
{
  std::string text;
  text.reserve( levels * 6 + 2 );
  for( size_t i = 0; i < levels; ++i )
    text += "{\"a\":";
  text += "{}";
  text.append( levels, '}' );
  return text;
}

/// A field of an operation that passes validate() with any valid JSON in that field; validate() runs validate() of the
/// operation with the given JSON in the field
struct json_field
{
  std::string name;
  std::function< void( const std::string& json ) > validate;
};

std::vector< json_field > json_fields()
{
  std::vector< json_field > fields;
  fields.push_back( { "account_create.json_metadata", []( const std::string& json )
  {
    account_create_operation op;
    op.fee = asset( 0, HIVE_SYMBOL );
    op.creator = "alice";
    op.new_account_name = "bob";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "account_create_with_delegation.json_metadata", []( const std::string& json )
  {
    account_create_with_delegation_operation op;
    op.fee = asset( 0, HIVE_SYMBOL );
    op.delegation = asset( 0, VESTS_SYMBOL );
    op.creator = "alice";
    op.new_account_name = "bob";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "account_update.json_metadata", []( const std::string& json )
  {
    account_update_operation op;
    op.account = "alice";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "account_update2.json_metadata", []( const std::string& json )
  {
    account_update2_operation op;
    op.account = "alice";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "account_update2.posting_json_metadata", []( const std::string& json )
  {
    account_update2_operation op;
    op.account = "alice";
    op.posting_json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "comment.json_metadata", []( const std::string& json )
  {
    comment_operation op;
    op.parent_permlink = "parent";
    op.author = "alice";
    op.permlink = "post";
    op.body = "body";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "create_claimed_account.json_metadata", []( const std::string& json )
  {
    create_claimed_account_operation op;
    op.creator = "alice";
    op.new_account_name = "bob";
    op.json_metadata = json;
    op.validate();
  } } );
  fields.push_back( { "custom_json.json", []( const std::string& json )
  {
    custom_json_operation op;
    op.required_posting_auths.insert( "alice" );
    op.id = "test";
    op.json = json;
    op.validate();
  } } );
  return fields;
}

/// What @p field.validate() threw with @p json, if it threw, run on a new thread with the default stack size
std::optional< std::string > validate_on_default_stack( const json_field& field, const std::string& json )
{
  std::optional< std::string > error;
  std::thread worker( [&]()
  {
    try
    {
      field.validate( json );
    }
    catch( const fc::exception& e )
    {
      error = e.to_string();
    }
    catch( const std::exception& e )
    {
      error = std::string( e.what() );
    }
  } );
  worker.join();
  return error;
}

} // namespace

BOOST_AUTO_TEST_SUITE( json_metadata_validation_tests )

BOOST_AUTO_TEST_CASE( small_json_passes_each_field )
{
  for( const json_field& field : json_fields() )
  {
    const std::optional< std::string > error = validate_on_default_stack( field, "{\"a\":[1,2]}" );
    BOOST_CHECK_MESSAGE( !error, field.name << ": " << error.value_or( "" ) );
  }
}

BOOST_AUTO_TEST_CASE( deep_opening_brackets_are_not_valid_json )
{
  for( size_t levels : deep_levels )
  {
    const std::string text = opening_brackets( levels );
    for( const json_field& field : json_fields() )
    {
      const std::optional< std::string > error = validate_on_default_stack( field, text );
      BOOST_REQUIRE_MESSAGE( error, field.name << " at " << levels << " levels: accepted" );
      BOOST_CHECK_MESSAGE( error->find( "JSON is not valid JSON" ) != std::string::npos,
                           field.name << " at " << levels << " levels: " << error->substr( 0, 500 ) );
    }
  }
}

BOOST_AUTO_TEST_CASE( deep_balanced_nesting_is_valid_json )
{
  for( size_t levels : deep_levels )
  {
    for( const std::string& text : { nested_arrays( levels ), nested_objects( levels ) } )
    {
      for( const json_field& field : json_fields() )
      {
        const std::optional< std::string > error = validate_on_default_stack( field, text );
        BOOST_CHECK_MESSAGE( !error, field.name << " at " << levels << " levels of " << text.substr( 0, 1 ) << ": "
                                     << error.value_or( "" ).substr( 0, 500 ) );
      }
    }
  }
}

BOOST_AUTO_TEST_SUITE_END()
