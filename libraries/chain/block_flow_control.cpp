#include <hive/chain/block_flow_control.hpp>

#include <appbase/application.hpp>

#include <hive/utilities/notifications.hpp>

#include <fc/io/json.hpp>

#include <fstream>

namespace hive { namespace chain {

namespace {
  std::ofstream& get_block_stats_jsonl_stream()
  {
    static std::ofstream stream( "block_stats.jsonl", std::ios::out | std::ios::app );
    return stream;
  }
}

block_flow_control::report_type block_flow_control::auto_report_type = block_flow_control::report_type::FULL;
block_flow_control::report_output block_flow_control::auto_report_output = block_flow_control::report_output::ILOG;

void block_stats::recalculate_times( fc::time_point fake_creation )
{
  auto original_creation = creation;
  creation = fake_creation;
  start_work = fake_creation + ( start_work - original_creation );
  end_work = fake_creation + ( end_work - original_creation );
  end_cleanup = fake_creation + ( end_cleanup - original_creation );
}

void block_flow_control::set_auto_report( const std::string& _option_type, const std::string& _option_output )
{
  if( _option_type == "NONE" )
    auto_report_type = report_type::NONE;
  else if( _option_type == "MINIMAL" )
    auto_report_type = report_type::MINIMAL;
  else if( _option_type == "REGULAR" )
    auto_report_type = report_type::REGULAR;
  else if( _option_type == "FULL" )
    auto_report_type = report_type::FULL;
  else
    FC_THROW_EXCEPTION( fc::parse_error_exception, "Unknown block stats report type" );

  if( _option_output == "LOG_NOTIFY" || _option_output == "BOTH" )
    auto_report_output = report_output::BOTH;
  else if( _option_output == "NOTIFY" )
    auto_report_output = report_output::NOTIFY;
  else if( _option_output == "ILOG" )
    auto_report_output = report_output::ILOG;
  else if( _option_output == "DLOG" )
    auto_report_output = report_output::DLOG;
  else if( _option_output == "JSONL" )
    auto_report_output = report_output::JSONL;
  else
    FC_THROW_EXCEPTION( fc::parse_error_exception, "Unknown block stats report output" );
}

void block_flow_control::on_write_queue_pop( uint32_t _inc_txs, uint32_t _ok_txs, uint32_t _fail_auth, uint32_t _fail_no_rc ) const
{
  stats.on_start_work( _inc_txs, _ok_txs, _fail_auth, _fail_no_rc );
  current_phase = phase::START;
}

void block_flow_control::on_fork_db_insert() const
{
  current_phase = phase::FORK_DB;
}

void block_flow_control::on_fork_apply() const
{
  current_phase = phase::FORK_APPLY;
  was_fork = true;
}

void block_flow_control::on_fork_ignore() const
{
  current_phase = phase::FORK_IGNORE;
  was_ignored = true;
}

void block_flow_control::on_fork_refuse() const
{
  was_refused = true;
  on_fork_ignore();
}

void block_flow_control::on_fork_producer_refuse() const
{
  was_producer_refused = true;
  on_fork_refuse();
}

void block_flow_control::on_fork_unchecked() const
{
  was_kept_unchecked = true;
  on_fork_ignore();
}

void block_flow_control::on_fork_normal() const
{
  current_phase = phase::FORK_NORMAL;
}

void block_flow_control::on_end_of_transactions() const
{
  current_phase = phase::TXS_EXECUTED;
}

void block_flow_control::on_end_of_apply_block() const
{
  current_phase = phase::APPLIED;
}

void block_flow_control::on_end_of_processing( uint32_t _exp_txs, uint32_t _fail_txs, uint32_t _ok_txs, uint32_t _post_txs, uint32_t _drop_txs, size_t _mempool_size, uint32_t _lib ) const
{
  stats.on_cleanup( _exp_txs, _fail_txs, _ok_txs, _post_txs, _drop_txs, _mempool_size, _lib );
  if( !except && current_phase == phase::APPLIED )
    current_phase = phase::END;
}

void block_flow_control::on_failure( const fc::exception& e ) const
{
  stats.on_end_work();
  except = e.dynamic_copy_exception();
}

void block_flow_control::on_worker_done( appbase::application& app ) const
{
  // such blocks may come in any number, so they don't get a line each
  if( auto_report_type == report_type::NONE || refused() || kept_unchecked() )
    return;

  fc::variant_object report = get_report( auto_report_type );
  switch( auto_report_output )
  {
  case report_output::BOTH:
  case report_output::NOTIFY:
    app.notify_information( "Block stats", "block_stats", report );
    if( auto_report_output != report_output::BOTH )
      break;
    //else
    //  continue to ILOG
  case report_output::ILOG:
    ilog( "Block stats:${report}", ( report ) );
    break;
  case report_output::JSONL:
    {
      auto& stream = get_block_stats_jsonl_stream();
      stream << fc::json::to_string( fc::variant( report ) ) << '\n';
      stream.flush();
    }
    break;
  default:
    dlog( "Block stats:${report}", ( report ) );
    if( fc::logger::get("default").is_enabled( fc::log_level::info ) )
    {
      fc::logger::get( "default" ).log( fc::log_message( FC_LOG_CONTEXT( info ),
        "#${num} lib:${lib} ${type} ${bp} txs:${txs} size:${size} offset:${offset} "
        "before:{inc:${inc} ok:${ok}} "
        "after:{exp:${exp} fail:${fail} appl:${appl} post:${post}} "
        "exec:{offset:${offset} pre:${pre} work:${work} post:${post} all:${all}} "
        "id:${id} ts:${ts}", report ) );
    }
    break;
  };
}

fc::variant_object block_flow_control::get_report( report_type rt ) const
{
  if( rt == report_type::NONE || full_block == nullptr )
    return fc::variant_object();

  const char* type = "";
  if( !finished() || except )
    type = "broken";
  else if( forked() )
    type = "forked";
  else if( ignored() )
    type = "ignored";
  else
    type = buffer_type();

  const auto& block_header = full_block->get_block_header();
  auto block_ts = block_header.timestamp;

  fc::variant_object_builder report;
  report
    ( "num", full_block->get_block_num() )
    ( "lib", stats.get_last_irreversible_block_num() )
    ( "type", type );
  if( rt != report_type::MINIMAL )
  {
    report
      ( "id", full_block->get_block_id() )
      ( "ts", block_ts )
      ( "bp", block_header.witness );
  }
  report
    ( "txs", full_block->get_full_transactions().size() )
    ( "size", full_block->get_uncompressed_block_size() )
    ( "offset", stats.get_ready_ts() - block_ts );
  if( rt != report_type::MINIMAL )
  {
    fc::variant_object_builder before;
    before
      ( "inc", stats.get_txs_processed_before_block() )
      ( "ok", stats.get_txs_accepted_before_block() );
    if( rt == report_type::FULL )
    {
      before
        ( "auth", stats.get_txs_with_failed_auth_before_block() )
        ( "rc", stats.get_txs_with_no_rc_before_block() );
    }
    report( "before", before.get() );
  }
  if( rt != report_type::MINIMAL )
  {
    fc::variant_object_builder after;
    after
      ( "exp", stats.get_txs_expired_after_block() )
      ( "fail", stats.get_txs_failed_after_block() )
      ( "appl", stats.get_txs_reapplied_after_block() )
      ( "post", stats.get_txs_postponed_after_block() )
      ( "drop", stats.get_txs_dropped_after_block() );
    if( rt == report_type::FULL )
    {
      after
        ( "size", stats.get_size_of_txs_left_after_block() );
    }
    report( "after", after.get() );
  }
  if( rt != report_type::MINIMAL )
  {
    fc::variant_object_builder exec;
    exec
      ( "offset", stats.get_creation_ts() - block_ts )
      ( "pre", stats.get_wait_time() )
      ( "work", stats.get_work_time() )
      ( "post", stats.get_cleanup_time() )
      ( "all", stats.get_total_time() );
    report( "exec", exec.get() );
  }

  return report.get();
}

inline void generate_block_flow_control::trigger_promise() const
{
  if( prom )
  {
    prom->set_value();
    prom.reset();
  }
}

void generate_block_flow_control::on_fork_db_insert() const
{
  // witness_plugin has its own version that supplements the work with broadcast of the block
  block_flow_control::on_fork_db_insert();
  stats.on_end_work();
}

void generate_block_flow_control::on_end_of_apply_block() const
{
  block_flow_control::on_end_of_apply_block();
  trigger_promise();
  // only now we can let the witness thread continue to potentially look if it has to produce new
  // block; if we set promise when we broadcast the block, the state would not yet reflect new
  // head block, so for witness plugin it would look like it should produce the same block again
}

void generate_block_flow_control::on_failure( const fc::exception& e ) const
{
  block_flow_control::on_failure( e );
  trigger_promise();
}

inline void p2p_block_flow_control::trigger_promise() const
{
  if( prom )
  {
    prom->set_value();
    prom.reset();
  }
}

void p2p_block_flow_control::on_fork_ignore() const
{
  block_flow_control::on_fork_ignore();
  trigger_promise();
  stats.on_end_work();
}

void p2p_block_flow_control::on_end_of_transactions() const
{
  block_flow_control::on_end_of_transactions();
  trigger_promise();
  stats.on_end_work();
}

void p2p_block_flow_control::on_failure( const fc::exception& e ) const
{
  block_flow_control::on_failure( e );
  trigger_promise();
}

fc::time_point_sec p2p_block_flow_control::get_block_timestamp() const
{
  return full_block->get_block_header().timestamp;
}

void sync_block_flow_control::on_worker_done( appbase::application& app ) const
{
  //do not generate report: many stats make no practical sense for sync blocks
  //and the excess logging seems to be slowing down sync
  //...with exception to last couple blocks of syncing
  if( ( fc::time_point::now() - get_block_timestamp() ) < HIVE_UP_TO_DATE_MARGIN__BLOCK_STATS )
  {
    stats.recalculate_times( get_block_timestamp() );
    block_flow_control::on_worker_done( app );
  }
}

void existing_block_flow_control::on_end_of_apply_block() const
{
  block_flow_control::on_end_of_apply_block();
  stats.on_end_work();
}

fc::time_point_sec existing_block_flow_control::get_block_timestamp() const
{
  return full_block->get_block_header().timestamp;
}

} } // hive::chain
