#pragma once

#include <appbase/application.hpp>

#include <fc/exception/exception.hpp>
#include <fc/log/logger.hpp>

#include <hive/utilities/data_collector.hpp>

/*
  The functions are inline because appbase links hive_utilities, so hive_utilities cannot link appbase: the caller does,
  as every plugin and program built on appbase already does. The code is kept in the application's statuses_signal_manager,
  which makes it per application instance.
*/

namespace hive { namespace utilities {

/**
  Requests that the application stops and that the program ends with exit_code, so that a stop caused by a failure does
  not read as a clean stop. The stop is requested only by application::generate_interrupt_request(), never by a signal.
  Thread-safe. The first code requested for an application is kept; a later request still raises the interrupt but
  does not replace the code. A code that would read as success (0, or a multiple of 256, which the process exit status
  truncates to 0) is logged as an error and replaced by 1.
*/
inline void request_failure_exit( appbase::application& app, int exit_code )
{
  if( exit_code % 256 == 0 )
  {
    elog( "Failure exit requested with code ${c}, which reads as success; exiting with code 1 instead", ( "c", exit_code ) );
    exit_code = 1;
  }
  if( !app.get_status().record_failure_exit_code( exit_code ) )
    wlog( "Failure exit requested with code ${c}; keeping code ${first} requested before",
      ( "c", exit_code )( "first", app.get_status().get_failure_exit_code() ) );
  app.generate_interrupt_request();
}

/// The exit code requested by request_failure_exit() for the application, 0 when none was requested.
inline int get_requested_failure_exit_code( const appbase::application& app )
{
  return app.get_status().get_failure_exit_code();
}

/**
  The status a program run by the application exits with when its run ended normally with normal_result: the
  requested failure exit code when one was requested, normal_result otherwise. Call it after application::wait(), so
  that a failure requested while plugins shut down counts too.
*/
inline int exit_status( const appbase::application& app, const int normal_result )
{
  const int requested = get_requested_failure_exit_code( app );
  return requested != 0 ? requested : normal_result;
}

} } // hive::utilities
