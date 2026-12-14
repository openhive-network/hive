#include <boost/test/unit_test.hpp>

#include <hive/utilities/failure_exit.hpp>

#include <appbase/application.hpp>

using hive::utilities::exit_status;
using hive::utilities::get_requested_failure_exit_code;
using hive::utilities::request_failure_exit;

BOOST_AUTO_TEST_SUITE( failure_exit_tests )

BOOST_AUTO_TEST_CASE( request_raises_interrupt_and_records_code )
{
  appbase::application app;
  BOOST_REQUIRE( !app.is_interrupt_request() );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( app ), 0 );

  request_failure_exit( app, 42 );

  BOOST_REQUIRE( app.is_interrupt_request() );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( app ), 42 );
}

BOOST_AUTO_TEST_CASE( first_requested_code_wins )
{
  appbase::application app;
  request_failure_exit( app, 42 );
  request_failure_exit( app, 43 );

  BOOST_REQUIRE( app.is_interrupt_request() );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( app ), 42 );
}

BOOST_AUTO_TEST_CASE( code_reading_as_success_is_replaced )
{
  {
    appbase::application app;
    request_failure_exit( app, 0 );
    BOOST_REQUIRE( app.is_interrupt_request() );
    BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( app ), 1 );
  }
  {
    // The process exit status keeps only the low 8 bits, so 256 would read as 0.
    appbase::application app;
    request_failure_exit( app, 256 );
    BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( app ), 1 );
  }
}

BOOST_AUTO_TEST_CASE( code_is_kept_per_application )
{
  appbase::application failed;
  appbase::application other;
  request_failure_exit( failed, 42 );

  BOOST_REQUIRE( !other.is_interrupt_request() );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( other ), 0 );

  request_failure_exit( other, 43 );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( failed ), 42 );
  BOOST_REQUIRE_EQUAL( get_requested_failure_exit_code( other ), 43 );
}

BOOST_AUTO_TEST_CASE( exit_status_prefers_requested_code )
{
  appbase::application app;
  BOOST_REQUIRE_EQUAL( exit_status( app, 0 ), 0 );
  BOOST_REQUIRE_EQUAL( exit_status( app, 3 ), 3 );

  app.generate_interrupt_request();
  BOOST_REQUIRE_EQUAL( exit_status( app, 0 ), 0 );

  request_failure_exit( app, 42 );
  BOOST_REQUIRE_EQUAL( exit_status( app, 0 ), 42 );
  BOOST_REQUIRE_EQUAL( exit_status( app, 3 ), 42 );
}

BOOST_AUTO_TEST_SUITE_END()
