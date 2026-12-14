#include <appbase/application.hpp>
#include <hive/manifest/plugins.hpp>

#include <hive/protocol/types.hpp>
#include <hive/protocol/version.hpp>

#include <hive/utilities/logging_config.hpp>
#include <hive/utilities/git_revision.hpp>
#include <hive/utilities/options_description_ex.hpp>
#include <hive/utilities/failure_exit.hpp>

#include <hive/plugins/account_by_key/account_by_key_plugin.hpp>
#include <hive/plugins/account_by_key_api/account_by_key_api_plugin.hpp>
#include <hive/plugins/chain/chain_plugin.hpp>
//#include <hive/plugins/condenser_api/condenser_api_plugin.hpp>
#include <hive/plugins/p2p/p2p_plugin.hpp>
#include <hive/plugins/webserver/webserver_plugin.hpp>
#include <hive/plugins/witness/witness_plugin.hpp>
#include <hive/plugins/state_snapshot/state_snapshot_plugin.hpp>

#include <fc/exception/exception.hpp>
#include <fc/interprocess/signals.hpp>
#include <fc/git_revision.hpp>
#include <fc/stacktrace.hpp>
#include <fc/locale.hpp>

#include <boost/exception/diagnostic_information.hpp>
#include <boost/program_options.hpp>
#include <boost/scope_exit.hpp>

#include <iostream>
#include <csignal>
#include <vector>

namespace bpo = boost::program_options;
using hive::protocol::version;
using std::string;

string version_string()
{
  fc::mutable_variant_object version_storage;
  hive::utilities::build_version_info(&version_storage);
  return fc::json::to_string(fc::mutable_variant_object("version", version_storage));
}

void info(const hive::protocol::chain_id_type& chainId)
  {
  ilog("------------------------------------------------------\n");
#ifdef USE_ALTERNATE_CHAIN_ID
# ifdef IS_TEST_NET
  ilog("            STARTING TEST NETWORK\n");
# else
  ilog("            STARTING MIRROR NETWORK\n");
# endif
  ilog("------------------------------------------------------");
  ilog("initminer private key: ${key}", ("key", HIVE_INIT_PRIVATE_KEY.key_to_wif() ) );
#else
  ilog("                @     @@@@@@    ,@@@@@%               ");
  ilog("               @@@@    (@@@@@*    @@@@@@              ");
  ilog("             %@@@@@@     @@@@@@    %@@@@@,            ");
  ilog("            @@@@@@@@@@    @@@@@@     @@@@@@           ");
  ilog("          ,@@@@@@@@@@@@     @@@@@@    @@@@@@          ");
  ilog("         @@@@@@@@@@@@@@@&    @@@@@@     @@@@@@        ");
  ilog("        @@@@@@@@@@@@@@@@@@    .@@@@@%    @@@@@@       ");
  ilog("      @@@@@@@@@@@@@@@@@@@@@(              .@@@@@%     ");
  ilog("       @@@@@@@@@@@@@@@@@@@@               @@@@@@      ");
  ilog("        *@@@@@@@@@@@@@@@@     @@@@@@    @@@@@@.       ");
  ilog("          @@@@@@@@@@@@@@    &@@@@@.    @@@@@@         ");
  ilog("           #@@@@@@@@@@     @@@@@@    #@@@@@/          ");
  ilog("             @@@@@@@@    /@@@@@/    @@@@@@            ");
  ilog("              @@@@@(    @@@@@@    .@@@@@&             ");
  ilog("                @@     @@@@@&    @@@@@@               \n");
  ilog("                STARTING HIVE NETWORK\n");
  ilog("------------------------------------------------------");
#endif
  ilog("initminer public key: ${key}", ("key", HIVE_INIT_PUBLIC_KEY_STR) );
  ilog("chain id: ${chain_id}", ("chain_id", std::string(chainId) ) );
  ilog("blockchain version: ${version}", ("version", fc::string(HIVE_BLOCKCHAIN_VERSION) ) );
  ilog("------------------------------------------------------\n");

  ilog("hived git_revision: \"${revision}\"\n", ("revision", fc::string(hive::utilities::git_revision_sha) ) );
  }

/// Runs hived in theApp; returns the exit code of a run that ends without an exception
static int run_hived( appbase::application& theApp, int argc, char** argv, const std::string& locale_fallback, bool& _started_loop )
{
  // Setup logging config
  theApp.add_logging_program_options();

  hive::utilities::options_description_ex options;
  options.add_options()
    ("backtrace", bpo::value< string >()->default_value( "yes" ), "Whether to print backtrace on SIGSEGV" );
  theApp.add_program_options( hive::utilities::options_description_ex(), options );

  if( theApp.is_interrupt_request() ) return 0;

  hive::plugins::register_plugins( theApp );

  if( theApp.is_interrupt_request() ) return 0;

  theApp.set_version_string( version_string() );
  theApp.set_app_name( "hived" );

  if( theApp.is_interrupt_request() ) return 0;

  // These plugins are included in the default config
  theApp.set_default_plugins<
    hive::plugins::witness::witness_plugin,
    hive::plugins::account_by_key::account_by_key_plugin,
    hive::plugins::account_by_key::account_by_key_api_plugin,
    hive::plugins::state_snapshot::state_snapshot_plugin >();

  if( theApp.is_interrupt_request() ) return 0;

  // These plugins are loaded regardless of the config
  auto initializationResult = theApp.initialize<
      hive::plugins::chain::chain_plugin,
      hive::plugins::p2p::p2p_plugin,
      hive::plugins::webserver::webserver_plugin >
      ( argc, argv );

  if( theApp.is_interrupt_request() ) return 0;

  if( !initializationResult.should_start_loop() ) 
    return initializationResult.get_result_code();
  else theApp.notify_status("starting");

  _started_loop = true;

  theApp.load_logging_config();

  if( !locale_fallback.empty() )
    wlog( "${message}", ( "message", locale_fallback ) );

  try
  {
    auto& chainPlugin = theApp.get_plugin<hive::plugins::chain::chain_plugin>();
    theApp.finish_request = [&chainPlugin](){ chainPlugin.finish_request(); };
    auto chainId = chainPlugin.db().get_chain_id();
    info(chainId);
  }
  catch(const std::exception& e)
  {
    if( theApp.is_interrupt_request() )
    {
      ilog("Error ${error} occured, but it's skipped because the application is closing",("error", e.what()));
    }
    else
      throw;
  }

  if( theApp.get_args().at( "backtrace" ).as< string >() == "yes" )
  {
    fc::print_stacktrace_on_segfault();
  }

  if( theApp.is_interrupt_request() ) return 0;

  try
  {
    theApp.startup();
  }
  catch( const fc::exception& e )
  {
    if( !theApp.get_plugin<hive::plugins::chain::chain_plugin>().startup_refused() )
      throw;
    elog( e.to_detail_string() );
    elog( "hived refused to start; a restart will not change that. Exiting with code ${c}.",
      ( "c", hive::plugins::chain::STARTUP_REFUSED_EXIT_CODE ) );
    return hive::plugins::chain::STARTUP_REFUSED_EXIT_CODE;
  }
  theApp.notify_status("chain API ready");

  if( theApp.is_interrupt_request() ) return 0;

  theApp.wait4interrupt_request();

  return initializationResult.get_result_code();
}

int main( int argc, char** argv )
{
  // First, before any thread starts. hived writes what it changed to its log once logging is configured.
  const std::string locale_fallback = fc::sanitize_locale_environment( false );

  try
  {
    appbase::application theApp;
    bool _started_loop = false;
    int result = 0;

    theApp.init_signals_handler();
    theApp.init_logging_thread();

    {
      BOOST_SCOPE_EXIT(&theApp, &_started_loop)
      {
        /*
          Not quit(): it sends SIGINT to the process, and a SIGINT still pending when wait() removes
          the signal handlers at the end of shutdown terminates the process, so a clean exit would
          be reported as death by signal. The interrupt flag alone ends wait().
        */
        if( !theApp.is_interrupt_request() )
          theApp.generate_interrupt_request();
        theApp.wait();
        if( theApp.is_thread_closed() && _started_loop )
          ilog("exited cleanly");
      } BOOST_SCOPE_EXIT_END

      result = run_hived( theApp, argc, argv, locale_fallback, _started_loop );
    }

    // After the shutdown above, so that a failure requested while plugins shut down counts too.
    return hive::utilities::exit_status( theApp, result );
  }
  catch ( const boost::exception& e )
  {
    elog( boost::diagnostic_information(e) );
  }
  catch ( const fc::exception& e )
  {
    elog( e.to_detail_string() );
  }
  catch ( const std::exception& e )
  {
    elog( e.what() );
  }
  catch ( ... )
  {
    elog( "unknown exception" );
  }

  return -1;
}
