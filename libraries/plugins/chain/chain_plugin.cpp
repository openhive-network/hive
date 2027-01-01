#include <hive/plugins/chain/chain_plugin.hpp>

#include <appbase/application.hpp>

#include <hive/chain/applied_block_releaser.hpp>
#include <hive/chain/blockchain_worker_thread_pool.hpp>
#include <hive/chain/block_storage_interface.hpp>
#include <hive/chain/notifications.hpp>
#include <hive/chain/rc/rc_utility.hpp>
#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/db_with.hpp>
#include <hive/chain/irreversible_block_writer.hpp>
#include <hive/chain/sync_block_writer.hpp>

#include <hive/chain/external_storage/memory_comment_archive.hpp>
#include <hive/chain/external_storage/placeholder_comment_archive.hpp>
#include <hive/chain/external_storage/rocksdb_comment_archive.hpp>
#include <hive/chain/external_storage/state_snapshot_provider.hpp>

#include <hive/plugins/chain/abstract_block_producer.hpp>
#include <hive/plugins/chain/snapshot_load_marker.hpp>

#include <hive/plugins/statsd/utility.hpp>

#include <hive/utilities/notifications.hpp>
#include <hive/utilities/benchmark_dumper.hpp>
#include <hive/utilities/database_configuration.hpp>
#include <hive/utilities/signal.hpp>

#include <fc/thread/thread.hpp>
#include <fc/string.hpp>
#include <fc/io/json.hpp>
#include <fc/io/fstream.hpp>

#include <boost/asio.hpp>
#include <boost/optional.hpp>
#include <boost/signals2.hpp>
//#include <boost/bind/bind.hpp>
#include <boost/preprocessor/stringize.hpp>
#include <boost/scope_exit.hpp>
#include <boost/thread/future.hpp>

#include <thread>
#include <chrono>
#include <memory>
#include <iostream>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <map>
#include <optional>
#include <string>
#include <algorithm>
#include <cctype>
#include <limits>

namespace hive { namespace plugins { namespace chain {

#define BENCHMARK_FILE_NAME "replay_benchmark.jsonl"
#define ADVANCED_BENCHMARK_FILE_NAME "advanced_benchmark.json"

using namespace hive;

using fc::flat_map;
using hive::chain::block_id_type;

using index_memory_details_cntr_t = hive::utilities::benchmark_dumper::index_memory_details_cntr_t;
using comment_archive_details_t = hive::utilities::benchmark_dumper::comment_archive_details_t;
using get_stat_details_t = hive::utilities::benchmark_dumper::get_stat_details_t;
using summary_type = hive::utilities::benchmark_dumper::summary_type;

#define NUM_THREADS 1

typedef fc::static_variant<
  std::shared_ptr< p2p_block_flow_control >,
  std::shared_ptr< transaction_flow_control >,
  std::shared_ptr< generate_block_flow_control >
> write_request_ptr;

struct write_context
{
  write_request_ptr             req_ptr;
  // set for a fast-confirm of the shape the node takes: the sender it counts against, in its own lane or, past the
  // sender's room there, in the ordinary queue
  std::optional< std::string >  fast_confirm_sender;
  bool                          fast_confirm_in_lane = false;
};

namespace detail {

/// Parses a "<first>-<last>" block range, first below last.
std::pair< uint32_t, uint32_t > parse_block_range( const std::string& range )
{
  auto parse_block = [&range]( const std::string& number ) -> uint32_t
  {
    FC_ASSERT( !number.empty() && number.size() <= 10 && std::all_of( number.begin(), number.end(), []( char c ) { return std::isdigit( static_cast< unsigned char >( c ) ); } ),
      "Block range `${r}` is not <first>-<last>", ("r", range) );
    const uint64_t block = std::stoull( number );
    FC_ASSERT( block <= std::numeric_limits< uint32_t >::max(), "Block number ${b} in block range `${r}` is too large", ("b", number)("r", range) );
    return static_cast< uint32_t >( block );
  };

  const auto separator = range.find( '-' );
  FC_ASSERT( separator != std::string::npos, "Block range `${r}` is not <first>-<last>", ("r", range) );
  const uint32_t first = parse_block( range.substr( 0, separator ) );
  const uint32_t last = parse_block( range.substr( separator + 1 ) );
  FC_ASSERT( first < last, "Block range `${r}` must end after it starts", ("r", range) );
  return { first, last };
}

class chain_plugin_impl
{
  public:
    chain_plugin_impl( appbase::application& app ):
      thread_pool( app ),
      db( app ),
      webserver( app.get_plugin<hive::plugins::webserver::webserver_plugin>() ),
      theApp( app )
    {}

    ~chain_plugin_impl()
    {
      hive::utilities::disconnect_signal( dumper_post_apply_block );

      stop_write_processing();

      hive::utilities::disconnect_signal( chain_sync_con );
    }

    void register_snapshot_provider(state_snapshot_provider& provider)
    {
      snapshot_provider = &provider;
    }

    bool is_interrupt_request() const;
    bool is_running() const;
    fc::microseconds get_time_gap_to_live_sync( const fc::time_point_sec& head_block_time );

    void disable_p2p( bool also_disable_work = true );

    void start_write_processing();
    void stop_write_processing();

    bool start_replay_processing( std::shared_ptr< block_write_i > reindex_block_writer,
                                  hive::chain::blockchain_worker_thread_pool& thread_pool );

    void decide_snapshot_load();
    void initial_settings();
    void open();
    bool replay_blockchain( const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool );
    void process_snapshot_dump_request();
    void process_snapshot_load_request();
    void log_newer_snapshot() const;
    void finish_snapshot_load();
    void check_data_consistency( const block_read_i& block_reader );
    [[noreturn]] void refuse_startup( const std::string& reason );

    void prepare_work( bool started );
    void work();

    void write_default_database_config( bfs::path& p );
    void setup_benchmark_dumper();
    void dump_benchmark_summary( summary_type summary );

    bool push_transaction( const std::shared_ptr<full_transaction_type>& full_transaction, uint32_t skip, bool hold_unrelayed );
    bool push_block( const block_flow_control& block_ctrl, uint32_t skip );

    bool test_checkpoint( const std::shared_ptr<full_block_type>& block );

    void finish_request();

    using block_log_open_args=block_storage_i::block_log_open_args;

    uint64_t                         shared_memory_size = 0;
    uint16_t                         shared_file_full_threshold = 0;
    uint16_t                         shared_file_scale_rate = 0;
    uint32_t                         chainbase_flags = 0;
    bfs::path                        shared_memory_dir;
    bfs::path                        comments_storage_path;
    uint64_t                         comments_block_cache_size = 0;
    rocksdb_trace_config             comments_trace;
    bool                             replay = false;
    bool                             resync   = false;
    bool                             readonly = false;
    bool                             check_locks = false;
    bool                             validate_invariants = false;
    bool                             dump_memory_details = false;
    bool                             benchmark_is_enabled = false;
    bool                             statsd_on_replay = false;
    uint32_t                         stop_replay_at = 0;
    uint32_t                         stop_at_block = 0;
    uint32_t                         exit_at_block = 0;
    bool                             exit_before_sync = false;
    bool                             force_replay = false;
    bool                             validate_during_replay = false;
    bool                             validate_operations_during_replay = false;
    uint32_t                         benchmark_interval = 0;
    uint32_t                         flush_interval = 0;
    uint32_t                         live_flush_interval = 1;
    bool                             replay_in_memory = false;
    std::vector< std::string >       replay_memory_indices{};
    bool                             enable_block_log_compression = true;
    bool                             enable_block_log_auto_fixing = true;
    bool                             load_snapshot = false;
    std::string                      load_snapshot_name; // --load-snapshot
    std::string                      load_snapshot_if_no_state_name; // --load-snapshot-if-no-state
    std::string                      snapshot_to_load; // set by decide_snapshot_load() when load_snapshot is true
    std::optional< snapshot_load_marker::pending_load > pending_snapshot_load; // as found at startup
    bool                             resume_replay_after_snapshot_load = false;
    bool                             startup_refused = false;
    bool                             dump_snapshot = false;
    int                              block_log_compression_level = 15;
    flat_map<uint32_t,block_id_type> checkpoints;
    bool                             last_pushed_block_was_before_checkpoint = false;
    bool                             stop_at_block_interrupt_request = false;
    uint64_t                         max_mempool_size = 0;
    uint16_t                         flood_relay_percent = 75;
    // db._pending_tx_size as of the end of the last write queue item, for readers that hold no lock; it is not
    // updated in the middle of an item, so the pool emptied while a block is applied is never seen
    std::atomic<uint64_t>            published_pending_tx_size{0};
    // db.get_relay_limit() and the maximum block size as of the end of the last write queue item
    std::atomic<uint64_t>            published_relay_limit{0};
    std::atomic<uint32_t>            published_maximum_block_size{0};

    enum class comment_archive_type
    {
      NONE, MEMORY, ROCKSDB
    };
    comment_archive_type             comment_archive_choice = comment_archive_type::ROCKSDB;

    // A block whose timestamp is at most this far ahead of the local clock is pushed immediately.
    // Witnesses intentionally produce up to 500ms before their slot time (see witness_plugin), so
    // this must stay comfortably above that; the remainder is the clock skew (relative to the
    // producer) a node tolerates before it starts delaying blocks.
    fc::microseconds block_accept_lead_time = fc::seconds(1);
    // A block further ahead than block_accept_lead_time, but no further than this, is held and
    // pushed once it comes within block_accept_lead_time. Anything beyond this is rejected.
    uint32_t allow_future_time = 5;

    // Number of blocks currently parked in a hold inside check_time_in_block(), and the most that
    // may be parked at once. Each held block pins an fc task (and its stack) plus the block body
    // for up to allow_future_time - block_accept_lead_time seconds, so the count must be bounded
    // or a peer could park an arbitrary amount of memory by flooding us with cheaply fabricated
    // future-timestamped blocks (they are only validated after the hold). The honest network
    // essentially never has more than one block in hold at a time (one block per slot, and a hold
    // at all means its producer is over a second fast), so a small cap loses nothing; a block
    // arriving with the cap reached is rejected exactly as a too-far-future block is.
    std::atomic<uint32_t> held_block_count{0};
    static constexpr uint32_t max_held_blocks = 4;

    std::shared_ptr< std::thread >   write_processor_thread;

    // the queues, `queued_fast_confirms`, `overflowed_fast_confirms` and `running` are guarded by the queue_mutex
    std::mutex                       queue_mutex;
    std::condition_variable          queue_condition_variable;

    typedef std::shared_ptr<write_context> t_write_context_ptr;
    typedef std::queue<t_write_context_ptr> t_write_queue;
    // the writer serves blocks first, then fast-confirms, then the other transactions, each queue in order
    t_write_queue                    priority_write_queue;
    t_write_queue                    fast_confirm_write_queue;
    t_write_queue                    write_queue;
    // how many fast-confirms each sender has in fast_confirm_write_queue
    std::map< std::string, uint32_t > queued_fast_confirms;
    // how many fast-confirms each sender has in write_queue, past its room in the lane.  While it has any, its later ones
    // follow them there rather than taking the lane again as it drains: a sender's approvals are applied in the order they
    // came, as one applied ahead of older ones makes their blocks irreversible, and those are then ignored
    std::map< std::string, uint32_t > overflowed_fast_confirms;
    // A sender's fast-confirms past this many take write_queue, so that the lane holds a bounded number per sender and
    // one sender's do not delay another's.  A peer relays one approval per witness and block, and the lane is served
    // before any other transaction, so its approvals drain as fast as they come; this admits two blocks' worth from
    // every witness at once
    static constexpr uint32_t max_queued_fast_confirms_per_sender = 2 * HIVE_MAX_WITNESSES;

    void add_to_any_queue( t_write_queue& any_queue, const t_write_context_ptr& ctx )
    {
      std::lock_guard<std::mutex> lock( queue_mutex );
      FC_ASSERT( ctx );
      any_queue.push( ctx );
      queue_condition_variable.notify_one();
    }

    void add_to_priority_write_queue( const t_write_context_ptr& ctx )
    {
      add_to_any_queue( priority_write_queue, ctx );
    }

    /// queues @p ctx, a request for @p tx_ctrl, in fast_confirm_write_queue if it is a fast-confirm of the shape the
    /// node takes, its sender has room there and none of its sender's fast-confirms waits in write_queue, in write_queue
    /// otherwise
    void add_to_transaction_write_queue( const t_write_context_ptr& ctx, const transaction_flow_control& tx_ctrl )
    {
      const std::shared_ptr< full_transaction_type >& full_transaction = tx_ctrl.get_full_transaction();
      const bool fast_confirm = db.is_fast_confirm_transaction( full_transaction ) &&
                                hive::chain::has_acceptable_fast_confirm_shape( *full_transaction );
      std::lock_guard<std::mutex> lock( queue_mutex );
      if( fast_confirm )
      {
        const std::string& sender = tx_ctrl.get_sender();
        ctx->fast_confirm_sender = sender;
        const auto queued = queued_fast_confirms.find( sender );
        ctx->fast_confirm_in_lane = overflowed_fast_confirms.find( sender ) == overflowed_fast_confirms.end() &&
                                    ( queued == queued_fast_confirms.end() || queued->second < max_queued_fast_confirms_per_sender );
        if( ctx->fast_confirm_in_lane )
        {
          ++queued_fast_confirms[ sender ];
          fast_confirm_write_queue.push( ctx );
        }
        else
        {
          ++overflowed_fast_confirms[ sender ];
          write_queue.push( ctx );
        }
      }
      else
        write_queue.push( ctx );
      queue_condition_variable.notify_one();
    }

    /// requires queue_mutex held
    bool write_queues_empty() const
    {
      return priority_write_queue.empty() && fast_confirm_write_queue.empty() && write_queue.empty();
    }

    /// requires queue_mutex held
    size_t write_queues_size() const
    {
      return priority_write_queue.size() + fast_confirm_write_queue.size() + write_queue.size();
    }

    /// takes the request the writer serves next; requires queue_mutex held and a queue not empty
    t_write_context_ptr pop_write_request()
    {
      t_write_queue& queue = !priority_write_queue.empty() ? priority_write_queue
                           : !fast_confirm_write_queue.empty() ? fast_confirm_write_queue
                           : write_queue;
      t_write_context_ptr cxt = queue.front();
      queue.pop();
      if( cxt->fast_confirm_sender )
      {
        std::map< std::string, uint32_t >& counts = cxt->fast_confirm_in_lane ? queued_fast_confirms : overflowed_fast_confirms;
        auto queued = counts.find( *cxt->fast_confirm_sender );
        if( --queued->second == 0 )
          counts.erase( queued );
      }
      return cxt;
    }

    bool                             running = true;

    int16_t                          write_lock_hold_time = HIVE_BLOCK_INTERVAL * 1000 / 6; // 1/6 of block time (millseconds)

    vector< string >                 loaded_plugins;
    fc::mutable_variant_object       plugin_state_opts;
    bfs::path                        database_cfg;

    hive::chain::blockchain_worker_thread_pool thread_pool;

    database                            db;
    int                                 block_log_split = -1;
    std::shared_ptr<block_storage_i>    block_storage;
    std::unique_ptr<sync_block_writer>  default_block_writer;

    std::string block_generator_registrant;
    std::shared_ptr< abstract_block_producer > block_generator;

    hive::utilities::benchmark_dumper   dumper;
    hive::chain::open_args              db_open_args;
    block_log_open_args                 bl_open_args;
    get_stat_details_t                  get_stat_details;
    chain::database::signal_connection_ptr  dumper_post_apply_block;

    state_snapshot_provider*            snapshot_provider = nullptr;
    bool                                is_p2p_enabled = true;
    bool                                is_work_enabled = true;
    bool                                allow_syncing = false;
    bool                                force_live_sync = false; 
    std::atomic<uint32_t>               peer_count = {0};

    fc::time_point cumulative_times_last_reported_time;
    fc::microseconds cumulative_time_waiting_for_locks;
    fc::microseconds cumulative_time_processing_blocks;
    fc::microseconds cumulative_time_processing_transactions;
    fc::microseconds cumulative_time_waiting_for_work;

    struct
    {
      /// Flag should be set to true, to allow immediate exit on scenarios where writer thread didn't start yet
      std::atomic_bool        status{true};
      /// Tells "writer thread not started yet" (status is true, started is false) from "write processing finished"
      std::atomic_bool        started{false};
      std::mutex              mtx;
      std::condition_variable cv;
    } finish;

    struct sync_progress_data
    {
      fc::time_point last_myriad_time;
      uint64_t       total_block_size;
      uint64_t       total_tx_count;
    };
    fc::optional<sync_progress_data> sync_progress;

    class write_request_visitor;

    using synchronization_type = boost::signals2::signal<void()>;
    synchronization_type                        on_sync;
    chain::database::signal_connection_ptr      chain_sync_con;
    hive::plugins::webserver::webserver_plugin& webserver;

    appbase::application& theApp;

  private:
    bool _push_block( const block_flow_control& block_ctrl );

    uint32_t reindex( const open_args& args, const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool );
    uint32_t reindex_internal( const open_args& args,
      const std::shared_ptr<full_block_type>& start_block, const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool );
    /**
      * @brief Check if replaying was finished and all blocks from `block_reader` were processed.
      *
      * If returns `true` then a synchronization is allowed.
      * If returns `false`, then opening a node should be forbidden.
      *
      * There are output-type arguments: `head_block_num_origin`, `head_block_num_state` for information purposes only.
      *
      * @return information if replaying was finished
      */
    bool is_reindex_complete( uint64_t* head_block_num_origin, uint64_t* head_block_num_state,
                              const block_read_i& block_reader ) const;
};

struct chain_plugin_impl::write_request_visitor
{
  write_request_visitor( chain_plugin_impl& _chain_plugin ) : cp( _chain_plugin ) {}

  uint32_t         last_block_number = 0;
  //cumulative data on transactions since last block
  uint32_t         count_tx_pushed = 0;
  uint32_t         count_tx_applied = 0;
  uint32_t         count_tx_failed_auth = 0;
  uint32_t         count_tx_failed_no_rc = 0;

  chain_plugin_impl& cp;
  t_write_context_ptr cxt;

  using result_type = uint32_t;

  void on_block( const block_flow_control* block_ctrl )
  {
    block_ctrl->on_write_queue_pop( count_tx_pushed, count_tx_applied, count_tx_failed_auth, count_tx_failed_no_rc );
    count_tx_pushed = 0;
    count_tx_applied = 0;
    count_tx_failed_auth = 0;
    count_tx_failed_no_rc = 0;
  }

  uint32_t operator()( std::shared_ptr< p2p_block_flow_control > p2p_block_ctrl )
  {
    try
    {
      if( cp.is_interrupt_request() )
        throw fc::exception(fc::canceled_exception_code, "interrupted by user");

      STATSD_START_TIMER("chain", "write_time", "push_block", 1.0f, cp.theApp)
      on_block( p2p_block_ctrl.get() );
      fc::time_point time_before_pushing_block = fc::time_point::now();
      BOOST_SCOPE_EXIT(this_, time_before_pushing_block, &statsd_timer) {
        this_->cp.cumulative_time_processing_blocks += fc::time_point::now() - time_before_pushing_block;
        STATSD_STOP_TIMER("chain", "write_time", "push_block")
      } BOOST_SCOPE_EXIT_END
      cp.push_block( *p2p_block_ctrl.get(), p2p_block_ctrl->get_skip_flags() );
      last_block_number = p2p_block_ctrl->get_full_block()->get_block_num();
    }
    catch( const fc::exception& e )
    {
      p2p_block_ctrl->on_failure( e );
    }
    catch( ... )
    {
      p2p_block_ctrl->on_failure( fc::unhandled_exception( FC_LOG_MESSAGE( warn,
        "Unexpected exception while pushing block." ), std::current_exception() ) );
    }
    p2p_block_ctrl->on_worker_done( cp.theApp );
    return last_block_number;
  }

  uint32_t operator()( std::shared_ptr< transaction_flow_control > tx_ctrl )
  {
    try
    {
      if( cp.is_interrupt_request() )
        throw fc::exception( fc::canceled_exception_code, "interrupted by user" );

      STATSD_START_TIMER( "chain", "write_time", "push_transaction", 1.0f, cp.theApp)
      fc::time_point time_before_pushing_transaction = fc::time_point::now();
      ++count_tx_pushed;
      const bool relay = cp.push_transaction( tx_ctrl->get_full_transaction(), database::skip_nothing, tx_ctrl->can_be_held() );
      tx_ctrl->set_relay( relay );
      // a fast-confirm is relayed exactly when it was recorded.  One submitted through the API that was ignored is
      // still checked as a recorded one is, so a bad signature is reported as such (accept_transaction() refuses it
      // in any case); a peer's isn't, whatever its sender, a key recovery being what ignoring it saves
      if( !relay && cp.db.is_fast_confirm_transaction( tx_ctrl->get_full_transaction() ) )
      {
        tx_ctrl->set_ignored();
        if( tx_ctrl->was_submitted_by_api() )
          cp.db.validate_ignored_fast_confirm( tx_ctrl->get_full_transaction() );
      }
      cp.cumulative_time_processing_transactions += fc::time_point::now() - time_before_pushing_transaction;
      STATSD_STOP_TIMER( "chain", "write_time", "push_transaction" )

      ++count_tx_applied;
    }
    catch( const hive::protocol::transaction_auth_exception& e )
    {
      tx_ctrl->on_failure( e );
      ++count_tx_failed_auth;
    }
    catch( const hive::chain::not_enough_rc_exception& e )
    {
      tx_ctrl->on_failure( e );
      ++count_tx_failed_no_rc;
    }
    catch( const fc::exception& e )
    {
      tx_ctrl->on_failure( e );
    }
    catch( ... )
    {
      elog("Unknown exception while pushing transaction.");
      tx_ctrl->on_failure( fc::unhandled_exception( FC_LOG_MESSAGE( warn,
        "Unexpected exception while pushing transaction." ), std::current_exception() ) );
    }
    tx_ctrl->on_worker_done( cp.theApp );
    return last_block_number;
  }

  uint32_t operator()( std::shared_ptr< generate_block_flow_control > generate_block_ctrl )
  {
    try
    {
      if( cp.is_interrupt_request() )
        throw fc::exception( fc::canceled_exception_code, "interrupted by user" );
      if( !cp.block_generator )
        FC_THROW_EXCEPTION( chain_exception, "Received a generate block request, but no block generator has been registered." );

      STATSD_START_TIMER( "chain", "write_time", "push_generate_block_request", 1.0f, cp.theApp )
      fc::time_point time_before_generating_block = fc::time_point::now();
      on_block( generate_block_ctrl.get() );
      cp.block_generator->generate_block( generate_block_ctrl.get() );
      last_block_number = generate_block_ctrl->get_full_block()->get_block_num();
      cp.cumulative_time_processing_blocks += fc::time_point::now() - time_before_generating_block;
      STATSD_STOP_TIMER( "chain", "write_time", "push_generate_block_request" )
    }
    catch( const fc::exception& e )
    {
      generate_block_ctrl->on_failure( e );
    }
    catch( ... )
    {
      generate_block_ctrl->on_failure( fc::unhandled_exception( FC_LOG_MESSAGE( warn,
        "Unexpected exception while generating block."), std::current_exception() ) );
    }
    generate_block_ctrl->on_worker_done( cp.theApp );
    return last_block_number;
  }
};

bool chain_plugin_impl::is_interrupt_request() const
{
  return theApp.is_interrupt_request() || stop_at_block_interrupt_request;
}

bool chain_plugin_impl::is_running() const
{
  return running && !is_interrupt_request();
}

fc::microseconds chain_plugin_impl::get_time_gap_to_live_sync( const fc::time_point_sec& head_block_time )
{
  if( force_live_sync )
    return fc::microseconds( -1 ); // Always considered synced
  return fc::time_point::now() - head_block_time - fc::minutes(1);
}

void chain_plugin_impl::disable_p2p( bool also_disable_work )
{
  is_p2p_enabled = false;
  if( also_disable_work )
    is_work_enabled = false;
}

void chain_plugin_impl::start_write_processing()
{
  finish.status = false;
  // set after status is cleared, so whoever sees started also sees status of the running writer
  finish.started = true;
  write_processor_thread = std::make_shared<std::thread>([&]()
  {
    try
    {
      BOOST_SCOPE_EXIT(this_)
      {
        this_->db.with_write_lock( [&]()
        {
          if( this_->last_pushed_block_was_before_checkpoint )
          {
            if( this_->db.head_block_num() >= this_->checkpoints.rbegin()->first )
              ilog( "Final checkpoint reached, normal block validation restored on exit." );
            else
              wlog( "main writer loop interrupted before last checkpoint was crossed and normal validation restored" );
            this_->last_pushed_block_was_before_checkpoint = false;
            this_->db.set_revision( this_->db.head_block_num() );
          }
        } );
        {
          std::lock_guard<std::mutex> _guard(this_->finish.mtx);
          this_->finish.status = true;
        }
        /// Notify waiting (main-thread) that starting shutdown procedure is allowed, since main-writer thread activity finished.
        this_->finish.cv.notify_one();
      } BOOST_SCOPE_EXIT_END

      uint32_t last_block_number = 0;
      fc::set_thread_name("write_queue");
      fc::thread::current().set_name("write_queue");
      cumulative_times_last_reported_time = fc::time_point::now();

      const int64_t nr_seconds = 10 * HIVE_BLOCK_INTERVAL;
      const fc::microseconds block_wait_max_time = fc::seconds(nr_seconds);

      const int64_t time_fragments = nr_seconds * 2;

      theApp.notify_status( "syncing" );
      ilog( "Write processing thread started." );
      bool is_syncing = is_p2p_enabled;
      // phase of work in progress, its summary is dumped when it ends
      std::optional< summary_type > benchmark_phase = is_syncing ? summary_type::sync : summary_type::live;
      if( !is_syncing )
      {
        // Under the write lock: unit-test fixtures also call notify_end_of_syncing() right after
        // startup, and two unserialized flushes corrupt the external storages' shared WriteBatch.
        db.with_write_lock( [&]() { db.notify_end_of_syncing(); } );
        //don't switch to live in writer (doesn't make a difference for API calls, but does for queen)
        //default_block_writer->set_is_at_live_sync();
        theApp.notify_status( "entering API mode" );
        wlog( "entering API mode" );
      }
      write_request_visitor req_visitor( *this );

      /* This loop monitors the write request queue and performs writes to the database. These
        * can be blocks or pending transactions. Because the caller needs to know the success of
        * the write and any exceptions that are thrown, a write context is passed in the queue
        * to the processing thread which it will use to store the results of the write. It is the
        * caller's responsibility to ensure the pointer to the write context remains valid until
        * the contained promise is complete.
        *
        * The loop has two modes, sync mode and live mode. In sync mode we want to process writes
        * as quickly as possible with minimal overhead. The outer loop busy waits on the queue
        * and the inner loop drains the queue as quickly as possible. We exit sync mode when the
        * head block is within 1 minute of system time.
        *
        * Live mode needs to balance between processing pending writes and allowing readers access
        * to the database. It will batch writes together as much as possible to minimize lock
        * overhead but will willingly give up the write lock after 500ms. The thread then sleeps for
        * 10ms. This allows time for readers to access the database as well as more writes to come
        * in. When the node is live the rate at which writes come in is slower and busy waiting is
        * not an optimal use of system resources when we could give CPU time to read threads.
        */
      fc::time_point last_popped_item_time = fc::time_point::now();
      fc::time_point last_msg_time = last_popped_item_time;
      fc::time_point wait_start_time = last_popped_item_time;

      while (true)
      {
        // print a message if we haven't gotten any new data in a while
        fc::time_point loop_start_time = fc::time_point::now();
        fc::microseconds time_since_last_popped_item = loop_start_time - last_popped_item_time;
        fc::microseconds time_since_last_message_printed = loop_start_time - last_msg_time;
        if (time_since_last_popped_item > block_wait_max_time && time_since_last_message_printed > block_wait_max_time)
        {
          if( is_p2p_enabled )
            wlog( "No P2P data (block/transaction) received in last ${t} seconds... peer_count=${peer_count}", ( "t", block_wait_max_time.to_seconds() )( "peer_count", peer_count.load() ) );
          else
            dlog( "No activity in last ${t} seconds...", ( "t", block_wait_max_time.to_seconds() ) );
          last_msg_time = loop_start_time; /// To avoid log pollution
        }

        // try to dequeue a block/transaction
        t_write_context_ptr cxt;
        {
          fc::microseconds max_time_to_wait = time_since_last_popped_item > block_wait_max_time ? block_wait_max_time - time_since_last_message_printed
                                                                                                : block_wait_max_time - time_since_last_popped_item;
          std::unique_lock<std::mutex> lock(queue_mutex);
          bool wait_timed_out = false;

          //divide `max_time_to_wait` into smaller fragments (~500ms) in order to check faster `is_running` status
          int64_t chunk_time = max_time_to_wait.count() / time_fragments;
          while (is_running() && write_queues_empty() && !wait_timed_out)
          {
            size_t cnt = 0;
            size_t wait_timed_out_cnt = 0;
            while( cnt < time_fragments && is_running() && write_queues_empty() && !wait_timed_out )
            {
              if( queue_condition_variable.wait_for(lock, std::chrono::microseconds(chunk_time)) == std::cv_status::timeout )
              {
                ++wait_timed_out_cnt;
              }

              ++cnt;
              wait_timed_out = wait_timed_out_cnt == time_fragments;
            }
          }

          if (!is_running()) // we woke because the node is shutting down
          {
            std::lock_guard<std::mutex> _guard(finish.mtx);
            finish.status = true;
            if( write_queues_empty() )
              break;
          }
          if (wait_timed_out) // we timed out, restart the while loop to print a "No P2P data" message
            continue;
          // otherwise, we woke because a write queue is non-empty
          cxt = pop_write_request();
        }

        cumulative_time_waiting_for_work += fc::time_point::now() - wait_start_time;
        last_popped_item_time = fc::time_point::now();

        fc::time_point write_lock_request_time = fc::time_point::now();
        fc::time_point_sec head_block_time;
        db.with_write_lock([&]()
        {
          uint32_t write_queue_items_processed = 0;
          fc::time_point write_lock_acquired_time = fc::time_point::now();
          fc::microseconds write_lock_acquisition_time = write_lock_acquired_time - write_lock_request_time;
          cumulative_time_waiting_for_locks += write_lock_acquisition_time;

          if( write_lock_acquisition_time > fc::milliseconds( 50 ) )
            wlog("write_lock_acquisition_time = ${write_lock_aquisition_time}us exceeds warning threshold of 50ms",
                 ("write_lock_aquisition_time", write_lock_acquisition_time.count()));
          fc_dlog(fc::logger::get("chainlock"), "write_lock_acquisition_time = ${write_lock_aquisition_time}us",
                 ("write_lock_aquisition_time", write_lock_acquisition_time.count()));
          STATSD_START_TIMER( "chain", "lock_time", "write_lock", 1.0f, theApp )
          while (true)
          {
            req_visitor.cxt = cxt;
            last_block_number = cxt->req_ptr.visit( req_visitor );
            published_pending_tx_size.store( db._pending_tx_size, std::memory_order_relaxed );
            published_relay_limit.store( db.get_relay_limit(), std::memory_order_relaxed );
            published_maximum_block_size.store( db.get_dynamic_global_properties().get_maximum_block_size(), std::memory_order_relaxed );

            ++write_queue_items_processed;

            if( !stop_at_block_interrupt_request && stop_at_block > 0 && stop_at_block == last_block_number )
            {
              ilog("Stopped ${mode} on user request. Last applied block number: ${n}.",
                ("n", last_block_number)("mode", is_syncing ? "syncing" : is_p2p_enabled ? "live mode" : "API mode" ));
              stop_at_block_interrupt_request = true;
              if( exit_at_block == 0 && is_p2p_enabled )
              {
                if( is_syncing )
                {
                  is_syncing = false;
                  dump_benchmark_summary( summary_type::sync );
                  benchmark_phase.reset(); // writer stops after reaching stop-at-block, so no other phase follows
                  db.notify_end_of_syncing();
                }
                theApp.notify_status( "entering API mode" );
                wlog( "entering API mode" );
              }
              else
              {
                // either we are about to exit or we are in queen mode? (disabled p2p)
                // we need to stop other plugins before we exit main loop
                theApp.generate_interrupt_request();
              }
            }

            if (!is_syncing && is_p2p_enabled) //if not syncing, we shouldn't take more than 500ms to process everything in the write queue
            {
              fc::time_point now = fc::time_point::now();
              fc::microseconds write_lock_held_duration = now - write_lock_acquired_time;
              if (write_lock_held_duration > fc::milliseconds(write_lock_hold_time))
              {
                wlog("Stopped processing write_queue before empty because we exceeded ${write_lock_hold_time}ms, "
                  "held lock for ${write_lock_held_duration}us, ${i} items left in queue",
                  (write_lock_hold_time)
                  ("write_lock_held_duration", write_lock_held_duration.count())
                  ("i", write_queues_size()));

                if ( is_running() ) {
                  break;
                }
                /**
                * Ensure the loop empties the write queue when the application is closing.
                * When the application is closing, the P2P plugin relies on the shutdown_mgr::wait
                * method to process all the blocks it pushed to the queue before exiting. In cases
                * where processing a block takes too long and the application is in the process of
                * closing (not running), the remaining blocks in the queue must be processed by the
                * 'req_visitor' in order to release the pending shutdown_mgr::wait. The blocks themselves
                * will not be modified, as the visitor's 'visit' method immediately returns when a
                * closing is pending. Instead, only the promises associated with the blocks will be triggered,
                * advancing the shutdown_mgr::wait process. Without this mechanism, the application would hang
                * while waiting for processing all the blocks in the queue.
                */
                write_lock_acquired_time = now; // prevent spamming of above warning during shutdown
              }
            }

            {
              std::unique_lock<std::mutex> lock(queue_mutex);
              if (!running || write_queues_empty())
              {
                fc::microseconds write_queue_processed_duration = fc::time_point::now() - write_lock_acquired_time;
                //if (write_queue_processed_duration > fc::milliseconds(500))
                  fc_dlog(fc::logger::get("chainlock"), "Emptied write_queue of ${write_queue_items_processed} items after ${write_queue_processed_duration}us (${per_item}us/item)",
                          (write_queue_items_processed)("write_queue_processed_duration", write_queue_processed_duration.count())
                          ("per_item", write_queue_processed_duration.count() / write_queue_items_processed));
                break;
              }
              cxt = pop_write_request();
            }

            last_popped_item_time = fc::time_point::now();
          } // while items in a write queue and time limit not exceeded for live sync
          head_block_time = db.head_block_time();
        }); // with_write_lock

        if (is_syncing && get_time_gap_to_live_sync( head_block_time ).count() < 0) //we're syncing, see if we are close enough to move to live sync
        {
          is_syncing = false;
          dump_benchmark_summary( summary_type::sync );
          benchmark_phase = summary_type::live;
          db.notify_end_of_syncing();
          default_block_writer->set_is_at_live_sync();
          theApp.notify_status("entering live mode");
          wlog("entering live mode");
        }

        wait_start_time = fc::time_point::now();
        fc::microseconds time_since_last_report = fc::time_point::now() - cumulative_times_last_reported_time;
        if (time_since_last_report > fc::seconds(30))
        {
          fc::microseconds total_recorded_times = cumulative_time_waiting_for_locks + cumulative_time_processing_blocks + cumulative_time_processing_transactions + cumulative_time_waiting_for_work;
          float percent_waiting_for_locks = cumulative_time_waiting_for_locks.count() / (float)time_since_last_report.count() * 100.f;
          float percent_processing_blocks = cumulative_time_processing_blocks.count() / (float)time_since_last_report.count() * 100.f;
          float percent_processing_transactions = cumulative_time_processing_transactions.count() / (float)time_since_last_report.count() * 100.f;
          float percent_waiting_for_work = cumulative_time_waiting_for_work.count() / (float)time_since_last_report.count() * 100.f;
          float percent_unknown = (time_since_last_report - total_recorded_times).count() / (float)time_since_last_report.count() * 100.f;

          std::ostringstream report;
          report << std::setprecision(2) << std::fixed
                 << "waiting for work: " << percent_waiting_for_work
                 << "%, waiting for locks: " << percent_waiting_for_locks
                 << "%, processing transactions: " << percent_processing_transactions
                 << "%, processing blocks: " << percent_processing_blocks
                 << "%, unknown: " << percent_unknown << "%";
          wlog("${report}", ("report", report.str()));

          cumulative_time_waiting_for_locks = fc::microseconds();
          cumulative_time_processing_blocks = fc::microseconds();
          cumulative_time_processing_transactions = fc::microseconds();
          cumulative_time_waiting_for_work = fc::microseconds();
          cumulative_times_last_reported_time = fc::time_point::now();
        }
      } // while running
      if( benchmark_phase )
        dump_benchmark_summary( *benchmark_phase );
      ilog("Write processing thread finished.");
      if( exit_at_block > 0 && exit_at_block == last_block_number )
      {
        ilog("Exiting application on user request, because requested block ${exit_at_block} reached (--exit-at-block).", (exit_at_block));
        // The flag alone ends application::wait(); a SIGINT sent to ourselves could still be pending
        // when the signal handlers are removed at the end of shutdown and kill the process.
        theApp.generate_interrupt_request();
      }
    }
    catch (const fc::exception& e)
    {
      elog("Unexpected exception is killing write_queue thread: ${e}", (e));
    }
    catch (const std::exception& e)
    {
      elog("Unexpected exception is killing write_queue thread: ${e}", ("e", e.what()));
    }
    catch (...)
    {
      elog("Unknown exception is killing write_queue thread.");
    }
  });
}

void chain_plugin_impl::stop_write_processing()
{
  theApp.notify_status("finished syncing");
  {
    std::unique_lock<std::mutex> lock(queue_mutex);
    running = false;
  }
  queue_condition_variable.notify_one();

  if( write_processor_thread )
  {
    ilog("Waiting for write processing thread finish...");
    write_processor_thread->join();
    ilog("Write processing thread stopped.");
  }

  write_processor_thread.reset();
}

bool chain_plugin_impl::start_replay_processing( 
  std::shared_ptr< block_write_i > reindex_block_writer,
  hive::chain::blockchain_worker_thread_pool& thread_pool )
{
  db.set_block_writer( reindex_block_writer.get() );

  BOOST_SCOPE_EXIT(this_) {
    this_->db.set_block_writer( this_->default_block_writer.get() );
  } BOOST_SCOPE_EXIT_END

  theApp.notify_status("replaying");
  bool replay_is_last_operation = 
    replay_blockchain( reindex_block_writer->get_block_reader(), thread_pool );
  theApp.notify_status("finished replaying");

  if( replay_is_last_operation )
  {
    if( !theApp.is_interrupt_request() )
    {
      ilog("Generating artificial interrupt request...");

      /*
        Triggering artificial signal.
        Whole application should be closed in identical way, as if it was closed by user.
        This case occurs only when `exit-before-sync` switch is used.
      */
      theApp.generate_interrupt_request();
    }
  }

  return replay_is_last_operation;
}

void chain_plugin_impl::initial_settings()
{
  db.set_block_writer( default_block_writer.get() );

  ilog( "Preparing comment archive..." );
  comments_handler::ptr comment_archive;
  switch( comment_archive_choice )
  {
  case comment_archive_type::NONE:
    ilog( "'NONE' - comments won't be archived" );
    comment_archive = std::make_shared<placeholder_comment_archive>( db );
    break;
  case comment_archive_type::MEMORY:
    ilog( "'MEMORY' - comments will be archived in separate index in memory" );
    comment_archive = std::make_shared<memory_comment_archive>( db );
    break;
  case comment_archive_type::ROCKSDB:
  default:
    ilog( "'ROCKSDB' - comments will be archived in RocksDB at ${csp}",
      ( "csp", comments_storage_path.c_str() ) );
    comment_archive = std::make_shared<rocksdb_comment_archive>( db, shared_memory_dir,
      comments_storage_path, theApp, comments_block_cache_size, comments_trace );
    break;
  }
  db.set_comments_handler( comment_archive );

  if( statsd_on_replay )
  {
    auto statsd = theApp.find_plugin< hive::plugins::statsd::statsd_plugin >();
    if( statsd != nullptr )
    {
      statsd->start_logging();
    }
  }

  ilog( "Starting chain with shared_file_size: ${n} bytes", ("n", shared_memory_size) );

  db.set_flush_interval( flush_interval );
  db.set_live_flush_interval( live_flush_interval );
  if( !checkpoints.empty() )
    thread_pool.set_last_checkpoint( checkpoints.rbegin()->first );
  db.set_require_locking( check_locks );

  db._max_mempool_size = max_mempool_size;
  db._flood_relay_percent = flood_relay_percent;

  get_stat_details = [ this ](index_memory_details_cntr_t& index_memory_details_cntr, comment_archive_details_t& comment_archive_stats, uint64_t& shm_free)
  {
    shm_free = db.get_free_memory();
    const auto& abstract_index_cntr = db.get_abstract_index_cntr();
    for (auto idx : abstract_index_cntr)
    {
      auto info = idx->get_statistics();
      index_memory_details_cntr.emplace_back(std::move(info._value_type_name), info._item_count,
        info._item_sizeof, info._item_additional_allocation, info._additional_container_allocation);
    }
    comment_archive_stats = comments_handler::stats;
  };

  fc::variant database_config;

  db_open_args.data_dir = theApp.data_dir() / "blockchain";
  db_open_args.shared_mem_dir = shared_memory_dir;
  db_open_args.comments_storage_path = comments_storage_path;
  db_open_args.shared_file_size = shared_memory_size;
  db_open_args.shared_file_full_threshold = shared_file_full_threshold;
  db_open_args.shared_file_scale_rate = shared_file_scale_rate;
  db_open_args.chainbase_flags = chainbase_flags;
  db_open_args.do_validate_invariants = validate_invariants;
  db_open_args.stop_replay_at = stop_replay_at;
  db_open_args.force_replay = force_replay;
  db_open_args.validate_during_replay = validate_during_replay;
  db_open_args.validate_operations_during_replay = validate_operations_during_replay;
  db_open_args.benchmark_is_enabled = benchmark_is_enabled;
  db_open_args.database_cfg = database_config;
  db_open_args.replay_in_memory = replay_in_memory;
  db_open_args.replay_memory_indices = replay_memory_indices;

  bl_open_args.data_dir = db_open_args.data_dir;
  bl_open_args.enable_block_log_compression = enable_block_log_compression;
  bl_open_args.enable_block_log_auto_fixing = enable_block_log_auto_fixing;
  bl_open_args.block_log_compression_level = block_log_compression_level;
  bl_open_args.replay = replay;
  bl_open_args.force_replay = force_replay;
}

void chain_plugin_impl::check_data_consistency( const block_read_i& block_reader )
{
  uint64_t head_block_num_origin = 0;
  uint64_t head_block_num_state = 0;

  auto _is_reindex_complete =
    is_reindex_complete( &head_block_num_origin, &head_block_num_state, block_reader );

  if( !_is_reindex_complete )
  {
    const std::string heads = " { \"block_log-head\": " + std::to_string( head_block_num_origin ) +
      ", \"state-head\": " + std::to_string( head_block_num_state ) + " }";
    if( head_block_num_state > head_block_num_origin )
      refuse_startup( "Error: The state is ahead of the block log. Aborting hived!" + heads );
    if( db.get_snapshot_loaded() )
    {
      wlog( "Replaying has to be forced, after snapshot's loading. { \"block_log-head\": ${b1}, \"state-head\": ${b2} }", ( "b1", head_block_num_origin )( "b2", head_block_num_state ) );
    }
    else
    {
      refuse_startup( "Error: Headblock and statefile are inconsistent, need to start hived with --replay-blockchain. Aborting hived!" + heads );
    }
  }
}

void chain_plugin_impl::refuse_startup( const std::string& reason )
{
  startup_refused = true;
  FC_THROW( "${reason}", ( reason ) );
}

namespace {

/// The subject of a message about the load recorded in the marker, which may not even name its snapshot.
std::string describe_pending_load( const snapshot_load_marker::pending_load& load, const bfs::path& shared_memory_dir )
{
  if( load.snapshot.empty() )
    return "The snapshot load recorded in " + snapshot_load_marker( shared_memory_dir ).path().string() + ", which is empty or cannot be read,";
  return "The load of snapshot `" + load.snapshot + "'";
}

} // namespace

void chain_plugin_impl::decide_snapshot_load()
{
  const bool load_if_no_state = !load_snapshot_if_no_state_name.empty();
  if( load_if_no_state && ( force_replay || resync || !load_snapshot_name.empty() ) )
    refuse_startup( "--load-snapshot-if-no-state cannot be combined with --force-replay, --resync-blockchain or --load-snapshot." );

  pending_snapshot_load = snapshot_load_marker( shared_memory_dir ).read();
  const bool load_unfinished = pending_snapshot_load && pending_snapshot_load->stage == snapshot_load_marker::load_stage::loading;

  if( !load_snapshot_name.empty() )
  {
    snapshot_to_load = load_snapshot_name;
  }
  else if( load_if_no_state )
  {
    if( !bfs::exists( shared_memory_dir / "shared_memory.bin" ) )
    {
      ilog( "No state found, loading snapshot `${s}'.", ( "s", load_snapshot_if_no_state_name ) );
      snapshot_to_load = load_snapshot_if_no_state_name;
    }
    else if( load_unfinished )
    {
      ilog( "${p} did not complete, loading snapshot `${s}'.",
        ( "p", describe_pending_load( *pending_snapshot_load, shared_memory_dir ) )( "s", load_snapshot_if_no_state_name ) );
      snapshot_to_load = load_snapshot_if_no_state_name;
    }
    else if( pending_snapshot_load )
    {
      ilog( "Snapshot `${p}' is loaded already, snapshot `${s}' is not loaded.",
        ( "p", pending_snapshot_load->snapshot )( "s", load_snapshot_if_no_state_name ) );
    }
    else
    {
      ilog( "Complete state found, snapshot `${s}' is not loaded.", ( "s", load_snapshot_if_no_state_name ) );
    }
  }
  load_snapshot = !snapshot_to_load.empty();
  db_open_args.load_snapshot = load_snapshot;
  bl_open_args.load_snapshot = load_snapshot;

  if( pending_snapshot_load && !load_snapshot && !force_replay && !resync )
  {
    const std::string pending_load = describe_pending_load( *pending_snapshot_load, shared_memory_dir );
    if( load_unfinished )
      refuse_startup( pending_load + " did not complete, so the state is unusable. "
        "Start hived with --load-snapshot-if-no-state=<snapshot> to load a snapshot again, or with --force-replay to rebuild the state from the block log." );
    // A resumed replay would start from genesis instead of the snapshot's block.
    if( !bfs::exists( shared_memory_dir / "shared_memory.bin" ) )
      refuse_startup( pending_load + " was left to replay the block log forward from the snapshot's block, but there is no state to resume it on. "
        "Start hived with --load-snapshot-if-no-state=<snapshot> to load a snapshot again, or with --force-replay to rebuild the state from the block log." );
    ilog( "Snapshot `${s}' was loaded, but the replay of the block log forward from its block did not complete; resuming it.",
      ( "s", pending_snapshot_load->snapshot ) );
    resume_replay_after_snapshot_load = true;
  }
}

void chain_plugin_impl::open()
{
  bool was_error = true;

  BOOST_SCOPE_EXIT(&was_error, &startup_refused, &thread_pool, &theApp)
  {
    if( was_error )
    {
      /// This is a hack - seems blockchain_worker_thread_pool is completely out of control in the errorneous cases and can lead to 2nd level crash 
      thread_pool.shutdown();

      // a refusal already says what to do instead
      if( !startup_refused )
        wlog( "Error opening database or block log. If the binary or configuration has changed, replay the blockchain explicitly using `--force-replay`." );
      theApp.notify_status("exitting with open database error");
    }
  } BOOST_SCOPE_EXIT_END

  try
  {
    setup_benchmark_dumper();

    if( load_snapshot )
    {
      FC_ASSERT( snapshot_provider != nullptr, "Snapshot loading requested, but no snapshot provider is registered" );
      try
      {
        snapshot_provider->verify_snapshot_load_request( snapshot_to_load );
      }
      catch( const fc::exception& )
      {
        startup_refused = true;
        elog( "Snapshot `${s}' cannot be loaded; the state is left as it is.", ( "s", snapshot_to_load ) );
        throw;
      }
    }

    if(resync)
    {
      wlog("resync requested: deleting block log and shared memory");
      default_block_writer->close();
      block_storage->close_storage();
      block_storage->wipe_storage_files( theApp.data_dir() / "blockchain" );
    }

    const snapshot_load_marker marker( shared_memory_dir );
    // Written before the first wipe, so that an interrupted load is never taken for a complete state.
    if( load_snapshot )
      marker.write( snapshot_load_marker::load_stage::loading, snapshot_to_load );

    const bool wipe_state = force_replay || load_snapshot || resync;
    if( wipe_state )
      db.wipe( shared_memory_dir );

    if( ( force_replay || resync ) && !load_snapshot )
      marker.clear();

    const auto refuse_unopenable_state = [&]()
    {
      startup_refused = true;
      const std::string snapshot = load_snapshot_if_no_state_name.empty() ? "<snapshot>" : load_snapshot_if_no_state_name;
      elog( "The existing state cannot be opened by this version of hived, and it is not wiped automatically. "
        "Start hived with --load-snapshot=${s} to replace it with a snapshot, or with --force-replay to rebuild it from the block log.",
        ( "s", snapshot ) );
    };
    const auto open_or_refuse = [&]( auto&& open_step )
    {
      try
      {
        open_step();
      }
      catch( const shm_state_definitions_mismatch_exception& )
      {
        if( !wipe_state )
          refuse_unopenable_state();
        throw;
      }
      catch( const blockchain_config_mismatch_exception& )
      {
        if( !wipe_state )
          refuse_unopenable_state();
        throw;
      }
    };
    open_or_refuse( [&]() { db.pre_open( db_open_args ); } );
    db.with_write_lock([&]()
    {
      block_storage->open_and_init( bl_open_args, true/*read_only*/, true/*allow_artifacts_regeneration*/, &db );
    });
    open_or_refuse( [&]() { db.open( db_open_args ); } );
  }
  catch( ... )
  {
    if( startup_refused )
      throw; // hived reports a refused start once, as it exits
    try { throw; } FC_LOG_AND_RETHROW()
  }

  was_error = false;
}

bool chain_plugin_impl::push_transaction( const std::shared_ptr<full_transaction_type>& full_transaction, uint32_t skip, bool hold_unrelayed )
{
  // outside the rethrow below, which captures the whole transaction
  hive::chain::require_acceptable_fast_confirm_shape( *full_transaction );
  hive::chain::require_acceptable_pending_signature_count( *full_transaction );
  const signed_transaction& trx = full_transaction->get_transaction(); // just for the rethrow
  try
  {
    if( not db.is_fast_confirm_transaction( full_transaction ) )
    {
      // skip_transaction_dupe_check prevents populating of transaction_index - check is done anyway
      // but with dedicated in-memory index for pending transactions
      db.process_non_fast_confirm_transaction( full_transaction, skip | database::skip_transaction_dupe_check );
      return hold_unrelayed ? db.relay_or_hold( full_transaction ) : db.is_worth_relaying( *full_transaction );
    }

    auto sf = [&]( std::shared_ptr<full_block_type> new_head_block, uint32_t old_last_irreversible )-> std::optional< uint32_t > {
      bool switched = false;
      try
      {
        hive::chain::detail::without_pending_transactions( db, existing_block_flow_control( new_head_block ),
          [&]() {
            try
            {
              const block_id_type& new_head_block_id = new_head_block->get_block_id();
              uint32_t new_head_block_num = new_head_block->get_block_num();

              uint32_t skip = db.get_node_skip_flags();
              switched = default_block_writer->switch_forks(
                new_head_block_id,
                new_head_block_num,
                skip,
                nullptr /*pushed_block_ctrl*/,
                db.head_block_id(), db.head_block_num(),
                [&] ( const std::shared_ptr< full_block_type >& fb,
                      uint32_t skip, const block_flow_control* block_ctrl )
                  { db.apply_block_extended(fb,skip,block_ctrl); },
                [&] ( const block_id_type end_block ) -> uint32_t
                  { return db.pop_block_extended( end_block ); }
                );
              if( switched )
                theApp.notify_fork(new_head_block_num, new_head_block_id.str());

              // when we switch forks, irreversibility will be re-evaluated at the end of every block pushed
              // on the new fork, so we don't need to mark the block as irreversible here
              return std::optional< uint32_t >( old_last_irreversible );
            }
            FC_CAPTURE_AND_RETHROW()
        });
      }
      catch( const fc::exception& )
      {
        return std::optional< uint32_t >( old_last_irreversible );
      }
      // a refused switch left the node on its chain, where the candidate irreversible block isn't
      if( !switched )
        return std::optional< uint32_t >( old_last_irreversible );
      return std::optional< uint32_t >();
    }; // end sf lambda

    // fast-confirm transactions are just processed in memory, they're not added to the blockchain
    return db.process_fast_confirm_transaction( full_transaction, sf );
  }
  FC_CAPTURE_AND_RETHROW((trx))
}

void chain_plugin_impl::finish_request()
{
  // Wake the write processor thread immediately so it doesn't have to wait
  // for its condition variable timeout (~500ms) before detecting shutdown.
  queue_condition_variable.notify_one();

  std::unique_lock<std::mutex> _guard( finish.mtx );
  finish.cv.wait( _guard, [this](){ return finish.status.load(); } );
}

bool chain_plugin_impl::test_checkpoint( const std::shared_ptr<full_block_type>& block )
{
  uint32_t block_num = block->get_block_num();
  bool before_last_checkpoint = !checkpoints.empty() && block_num <= checkpoints.rbegin()->first;

  if( before_last_checkpoint )
  {
    auto checkpointIt = checkpoints.find( block_num );
    if( checkpointIt != checkpoints.end() )
    {
      FC_ASSERT( block->get_block_id() == checkpointIt->second,
        "Block did not match checkpoint", ( "checkpoint", *checkpointIt )( "block_id", block->get_block_id() ) );
      ilog( "Checkpoint [${block_num},${id}] reached.", (block_num)( "id", block->get_block_id() ) );
      // Note: even though we could detect when it was final checkpoint, we can't execute
      // last_pushed_block_was_before_checkpoint related code until current block is fully processed
    }
  }

  return before_last_checkpoint;
}

bool chain_plugin_impl::push_block( const block_flow_control& block_ctrl, uint32_t skip )
{
  const std::shared_ptr<full_block_type>& full_block = block_ctrl.get_full_block();
  const signed_block& new_block = full_block->get_block();
  const signed_block_header& new_block_header = new_block;

  uint32_t block_num = full_block->get_block_num();
  const block_id_type block_id = full_block->get_block_id();
  if( !checkpoints.empty() && block_num <= checkpoints.rbegin()->first )
  {
    skip = database::skip_witness_signature
         | database::skip_transaction_signatures
         | database::skip_transaction_dupe_check // Note: transaction_index is not filled
      // | skip_fork_db Fork db cannot be skipped or else blocks will not be written out to block log
         | database::skip_block_size_check
         | database::skip_tapos_check
         | database::skip_authority_check
      // | skip_merkle_check While blockchain is being downloaded, txs need to be validated against block headers
         | database::skip_undo_history_check
         | database::skip_witness_schedule_check
         | database::skip_validate
         | database::skip_validate_invariants
         | database::skip_undo_block;
    last_pushed_block_was_before_checkpoint = true;
  }
  else if( last_pushed_block_was_before_checkpoint )
  {
    ilog( "Final checkpoint reached, resuming normal block validation." );
    last_pushed_block_was_before_checkpoint = false;
    db.set_revision( db.head_block_num() );
  }

  bool result = false;
  hive::chain::detail::with_skip_flags( db, skip, [&]()
  {
    // a block that changes nothing in the state needs no pending transactions taken out and applied again
    bool handled = false;
    try
    {
      handled = default_block_writer->push_block_without_state_change( full_block, block_ctrl, db.head_block_num(),
                                                                       db.head_block_id(), db.get_node_skip_flags() );
    }
    catch( unlinkable_block_exception& er )
    {
      FC_RETHROW_EXCEPTION( er, warn, "", FC_FORMAT_ARG_PARAMS( (new_block_header) ) );
    }
    FC_CAPTURE_AND_RETHROW( (block_num)(block_id) )
    if( handled )
      return;

    hive::chain::detail::without_pending_transactions( db, block_ctrl, [&]()
    {
      try
      {
        result = _push_block( block_ctrl );
        // nothing was applied: no witness is to confirm it
        if( !block_ctrl.refused() && !block_ctrl.kept_unchecked() )
          db.notify_finish_push_block( full_block );
        block_ctrl.on_end_of_apply_block();
      }
      catch( unlinkable_block_exception& er )
      {
        // we only need header (if anything at all) in most common case of block from unknown fork
        FC_RETHROW_EXCEPTION( er, warn, "", FC_FORMAT_ARG_PARAMS( (new_block_header) ) );
      }
      // capture only the block's identity, not the full block: this exception is sent to the
      // offending peer inside a closing_connection_message, and a full block nests deeper than
      // the serializer's recursion limit, making the message undecodable by the receiver
      FC_CAPTURE_AND_RETHROW( (block_num)(block_id) )
    });
  });

  // Growing the state file maps it again, so it waits until the block and the pending transactions restored after it
  // are fully processed and no scope above holds references into the old mapping.
  db.check_free_memory( false, block_num );

  //fc::time_point end_time = fc::time_point::now();
  //fc::microseconds dt = end_time - begin_time;
  //if( ( new_block.block_num() % 10000 ) == 0 )
  //   ilog( "push_block ${b} took ${t} microseconds", ("b", new_block.block_num())("t", dt.count()) );
  return result;
}

bool chain_plugin_impl::_push_block(const block_flow_control& block_ctrl)
{ try {
  const std::shared_ptr<full_block_type>& full_block = block_ctrl.get_full_block();
  const uint32_t skip = db.get_node_skip_flags();

  return default_block_writer->push_block(
    full_block,
    block_ctrl,
    db.head_block_num(),
    db.head_block_id(),
    skip,
    [&] ( const std::shared_ptr< full_block_type >& fb,
          uint32_t skip, const block_flow_control* block_ctrl )
    {
      test_checkpoint( fb );
      db.apply_block_extended(fb,skip,block_ctrl);
    },
    [&] ( const block_id_type end_block ) -> uint32_t
      { return db.pop_block_extended( end_block ); }
    );
} FC_CAPTURE_AND_RETHROW() }

uint32_t chain_plugin_impl::reindex( const open_args& args, const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool )
{
  reindex_notification note( args );

  BOOST_SCOPE_EXIT(this_,&note) {
    this_->db.notify_post_reindex(note);
  } BOOST_SCOPE_EXIT_END

  try
  {
    ilog( "Reindexing Blockchain" );


    if( theApp.is_interrupt_request() )
      return 0;

    uint32_t _head_block_num = db.head_block_num();

    std::shared_ptr<full_block_type> _head = block_reader.head_block();
    if( _head )
    {
      if( args.stop_replay_at == 0 )
        note.max_block_number = _head->get_block_num();
      else
        note.max_block_number = std::min( args.stop_replay_at, _head->get_block_num() );
    }
    else
      note.max_block_number = 0;//anyway later an assert is triggered

    note.force_replay = args.force_replay || _head_block_num == 0;
    note.validate_during_replay = args.validate_during_replay;

    db.notify_pre_reindex(note);

    default_block_writer->on_reindex_start();

    auto start_time = fc::time_point::now();
    HIVE_ASSERT( _head, block_log_exception, 
      "No blocks in ${block_storage_type} block storage (as specified by 'block-log-split' option). Cannot reindex an empty chain.",
      ("block_storage_type", block_log_split == 0 ? "memory only" : "file") );

    ilog( "Replaying blocks..." );

    db.with_write_lock( [&]()
    {
      std::shared_ptr<full_block_type> start_block;

      bool replay_required = true;

      if( _head_block_num > 0 )
      {
        if( args.stop_replay_at == 0 || args.stop_replay_at > _head_block_num )
          start_block = block_reader.read_block_by_num( _head_block_num + 1 );

        if( !start_block )
        {
          start_block = block_reader.read_block_by_num( _head_block_num );
          FC_ASSERT( start_block, "Head block number for state: ${h} but for `block_log` this block doesn't exist", ( "h", _head_block_num ) );

          replay_required = false;
        }
      }
      else
      {
        uint32_t tail_block_num = 1;
        start_block = block_reader.read_block_by_num( tail_block_num );
        FC_ASSERT( start_block, "Tail block number for state: ${h} but for `block_log` this block doesn't exist", ( "h", tail_block_num ) );
      }

      if( replay_required )
      {
        auto _last_block_number = start_block->get_block_num();
        if( _last_block_number && !args.force_replay )
          ilog("Resume of replaying. Last applied block: ${n}", ( "n", _last_block_number - 1 ) );

        note.last_block_number = reindex_internal( args, start_block, block_reader, thread_pool );
      }
      else
      {
        note.last_block_number = start_block->get_block_num();
      }

      db.set_revision( db.head_block_num() );

      //get_index< account_index >().indices().print_stats();
    });

    FC_ASSERT( block_reader.head_block()->get_block_num(), "this should never happen" );
    default_block_writer->on_reindex_end( block_reader.head_block() );

    auto end_time = fc::time_point::now();
    ilog("Done reindexing, elapsed time: ${elapsed_time} sec",
         ("elapsed_time", double((end_time - start_time).count()) / 1000000.0));

    note.reindex_success = true;

    return note.last_block_number;
  }
  FC_CAPTURE_AND_RETHROW( (args.data_dir)(args.shared_mem_dir)(block_log_split) )
}

uint32_t chain_plugin_impl::reindex_internal( const open_args& args,
  const std::shared_ptr<full_block_type>& start_block, const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool )
{
  uint64_t skip_flags = chain::database::skip_validate_invariants
                      | chain::database::skip_block_log
                      | chain::database::skip_undo_block; // needed to keep head block == LIB
  if (args.validate_during_replay)
    ulog("Doing full validation during replay at user request");
  else
  {
    skip_flags |= chain::database::skip_witness_signature |
      chain::database::skip_transaction_signatures |
      chain::database::skip_transaction_dupe_check |
      chain::database::skip_tapos_check |
      chain::database::skip_merkle_check |
      chain::database::skip_witness_schedule_check |
      chain::database::skip_authority_check;
    if (args.validate_operations_during_replay)
      ulog("Validating operations during replay at user request; signatures, authorities, TaPoS, duplicates, "
           "merkle roots and witness schedule are not checked");
    else
    {
      skip_flags |= chain::database::skip_validate; /// no need to validate operations
      ulog("Replaying without validation of operations, signatures, authorities, TaPoS, duplicates, "
           "merkle roots and witness schedule");
    }
  }

  uint32_t last_block_num = block_reader.head_block()->get_block_num();
  if( args.stop_replay_at > 0 && args.stop_replay_at < last_block_num )
    last_block_num = args.stop_replay_at;

  bool rat = fc::enable_record_assert_trip;
  bool as = fc::enable_assert_stacktrace;
  fc::enable_record_assert_trip = true; //enable detailed backtrace from FC_ASSERT (that should not ever be triggered during replay)
  fc::enable_assert_stacktrace = true;

  BOOST_SCOPE_EXIT( this_ ) { this_->db.clear_tx_status(); } BOOST_SCOPE_EXIT_END
  db.set_tx_status( chain::database::TX_STATUS_BLOCK );

  std::shared_ptr<full_block_type> last_applied_block;
  // drains when this function exits, including on interrupt or exception
  chain::applied_block_releaser block_releaser;
  const auto process_block = [&](const std::shared_ptr<full_block_type>& full_block) {
    test_checkpoint( full_block );
    const uint32_t current_block_num = full_block->get_block_num();

    if (current_block_num % 100000 == 0)
    {
      std::ostringstream percent_complete_stream;
      percent_complete_stream << std::fixed << std::setprecision(2) << double(current_block_num) * 100 / last_block_num;
      ulog("   ${current_block_num} of ${last_block_num} blocks = ${percent_complete}%   (${free_memory_megabytes}MB shared memory free)",
           ("percent_complete", percent_complete_stream.str())
           (current_block_num)(last_block_num)
           ("free_memory_megabytes", db.get_free_memory() >> 20));
    }

    db.apply_block(full_block, skip_flags);
    // usually the last reference to the previous block, so freeing it happens on the releaser's thread
    block_releaser.release( std::move( last_applied_block ) );
    last_applied_block = full_block;
    // as in push_block, between blocks: replay applies them outside any undo session
    db.check_free_memory( false, current_block_num );

    return !theApp.is_interrupt_request();
  };

  const uint32_t start_block_number = start_block->get_block_num();
  process_block(start_block);

  if (start_block_number < last_block_num)
    block_reader.process_blocks(start_block_number + 1, last_block_num, process_block, thread_pool);

  if (theApp.is_interrupt_request())
    ilog("Replaying is interrupted on user request. Last applied: (block number: ${n}, id: ${id})",
         ("n", last_applied_block->get_block_num())("id", last_applied_block->get_block_id()));

  fc::enable_record_assert_trip = rat; //restore flag
  fc::enable_assert_stacktrace = as;

  db.set_last_irreversible_block_data( last_applied_block );

  return last_applied_block->get_block_num();
}

bool chain_plugin_impl::is_reindex_complete( uint64_t* head_block_num_in_blocklog,
  uint64_t* head_block_num_in_db, const block_read_i& block_reader ) const
{
  std::shared_ptr<full_block_type> head = block_reader.head_block();
  uint32_t head_block_num_origin = head ? head->get_block_num() : 0;
  uint32_t head_block_num_state = db.head_block_num();
  ilog( "head_block_num_origin: ${o}, head_block_num_state: ${s}",
        ( "o", head_block_num_origin )( "s", head_block_num_state ) );

  if( head_block_num_in_blocklog ) //if head block number requested
    *head_block_num_in_blocklog = head_block_num_origin;

  if( head_block_num_in_db ) //if head block number in database requested
    *head_block_num_in_db = head_block_num_state;

  if( head_block_num_state > head_block_num_origin )
  elog( "Incorrect number of blocks in `block_log` vs `state`. { \"block_log-head\": ${head_block_num_origin}, \"state-head\": ${head_block_num_state} }",
      ( head_block_num_origin )(head_block_num_state ) );

  return head_block_num_origin == head_block_num_state;
}

bool chain_plugin_impl::replay_blockchain( const block_read_i& block_reader, hive::chain::blockchain_worker_thread_pool& thread_pool )
{
  try
  {
    ilog("Replaying blockchain on user request.");
    uint32_t last_block_number = 0;
    last_block_number = reindex( db_open_args, block_reader, thread_pool );

    dump_benchmark_summary( summary_type::replay );

    if( stop_replay_at > 0 && stop_replay_at == last_block_number )
    {
      ilog("Stopped blockchain replaying on user request. Last applied block number: ${n}.", ("n", last_block_number));
    }

    /*
      Returns information if the replay is last operation.
    */
    return theApp.is_interrupt_request()/*user triggered SIGINT/SIGTERM*/ || exit_before_sync;
  } FC_CAPTURE_LOG_AND_RETHROW( () )

  return true;
}

void chain_plugin_impl::process_snapshot_dump_request()
{
  if( snapshot_provider != nullptr )
    snapshot_provider->process_explicit_snapshot_dump_requests( db_open_args );
}

void chain_plugin_impl::process_snapshot_load_request()
{
  snapshot_provider->process_snapshot_load_request( snapshot_to_load, db_open_args );
  snapshot_load_marker( shared_memory_dir ).write( snapshot_load_marker::load_stage::replaying, snapshot_to_load );
}

void chain_plugin_impl::log_newer_snapshot() const
{
  if( snapshot_provider == nullptr )
    return;
  try
  {
    const auto snapshot_lib = snapshot_provider->find_snapshot_irreversible_block_num( load_snapshot_if_no_state_name );
    if( snapshot_lib && *snapshot_lib > db.head_block_num() )
      ilog( "Snapshot `${s}' (irreversible block ${b}) is newer than the state (head block ${h}). It is not loaded because the state is complete; "
        "load it with --load-snapshot to replace the state.",
        ( "s", load_snapshot_if_no_state_name )( "b", *snapshot_lib )( "h", db.head_block_num() ) );
  }
  catch( const fc::exception& e )
  {
    // The snapshot is not used, so a broken one must not stop a node with a complete state.
    wlog( "Cannot read snapshot `${s}' to compare it with the state: ${e}", ( "s", load_snapshot_if_no_state_name )( "e", e.to_string() ) );
  }
}

void chain_plugin_impl::finish_snapshot_load()
{
  if( !load_snapshot && !resume_replay_after_snapshot_load )
    return;
  if( is_reindex_complete( nullptr, nullptr, default_block_writer->get_block_reader() ) )
  {
    snapshot_load_marker( shared_memory_dir ).clear();
    ilog( "Snapshot load completed: the state is at the head of the block log." );
  }
  else
  {
    ilog( "The replay of the block log after the snapshot load did not reach its head; the next start resumes it." );
  }
}

void chain_plugin_impl::prepare_work( bool started )
{
  if( !started )
  {
    ilog( "Waiting for chain plugin to start" );
    chain_sync_con = hive::utilities::make_signal_connection_ptr( on_sync.connect( 0, [this]()
    {
      webserver.start_webserver();
    }) );
  }
  else
  {
      webserver.start_webserver();
  }
}

void chain_plugin_impl::work()
{
  ilog( "Started on blockchain with ${n} blocks, LIB: ${lb}", ("n", db.head_block_num())("lb", db.get_last_irreversible_block_num()) );

  bool good_bye = false;

  auto right_now_plus_margin = fc::time_point_sec(fc::time_point::now()) + allow_future_time;
  auto state_time = db.head_block_time();
  if (state_time != HIVE_GENESIS_TIME && // GENESIS (default value) is obiously allowed to be in future
      state_time > right_now_plus_margin) // also cut some sclack for compatibility with check_time_in_block
  {
    ilog( "Shutting down node due to time travel detected - state is from future (${state_time} vs ${right_now_plus_margin}).",
          (state_time)(right_now_plus_margin) );
    good_bye = true;
  }

  const bool exit_at_block_reached = exit_at_block > 0 && exit_at_block == db.head_block_num();
  if (this->exit_before_sync || exit_at_block_reached)
  {
    ilog("Shutting down node without performing any action on user request");
    good_bye = true;
  }

  if (good_bye)
  {
    theApp.generate_interrupt_request();
    return;
  }
  else
  {
    // Only reopen for writing if we might actually write new blocks.
    // If stop_at_block is set and we've already reached it, stay read-only to allow
    // multiple instances to share the same block_log via symlinks (useful for CI).
    if( stop_at_block == 0 || db.head_block_num() < stop_at_block )
    {
      block_storage->reopen_for_writing();
    }
    ilog( "Started on blockchain with ${n} blocks", ("n", db.head_block_num()) );
  }

  on_sync();
  start_write_processing();
}

void chain_plugin_impl::write_default_database_config( bfs::path &p )
{
  ilog( "writing database configuration: ${p}", ("p", p.string()) );
  fc::json::save_to_file( hive::utilities::default_database_configuration(), p );
}

void chain_plugin_impl::setup_benchmark_dumper()
{
  if( not dumper.is_initialized() )
  {
    if( dump_memory_details )
    {
      const bfs::path benchmark_file = theApp.data_dir() / BENCHMARK_FILE_NAME;
      ilog( "Database objects memory usage info will be dumped to ${f}", ( "f", benchmark_file.string() ) );
      dumper.initialize( benchmark_file.string() );
    }
    else
    {
      dumper.initialize();
    }

    if( benchmark_is_enabled )
    {
      const bfs::path advanced_benchmark_file = theApp.data_dir() / ADVANCED_BENCHMARK_FILE_NAME;
      // file from previous run would be mistaken for the current data until first dump
      boost::system::error_code ec;
      bfs::remove( advanced_benchmark_file, ec );
      ilog( "Execution times of evaluators and plugin reactions to notifications will be dumped to ${f}",
        ( "f", advanced_benchmark_file.string() ) );
      db.get_benchmark_dumper().set_file_name( advanced_benchmark_file.string() );
    }
  }
}

void chain_plugin_impl::dump_benchmark_summary( summary_type summary )
{
  // execution times are collected while blocks and transactions are processed, so there is nothing to show
  // before the first phase starts
  if( benchmark_is_enabled && summary != summary_type::initial )
    db.get_benchmark_dumper().dump( db.head_block_num() );

  if( benchmark_interval == 0 && !dump_memory_details )
    return;

  const hive::utilities::benchmark_dumper::measurement& data = dumper.dump( summary, db.head_block_num(), get_stat_details );
  ilog( "Performance report (${s} summary). Blocks: ${b}. Elapsed time: ${rt} ms (real), ${ct} ms (cpu). Memory usage: ${cm} (current), ${pm} (peak) kilobytes. Free space in SHM: ${sf} kilobytes.",
    ("s", summary)
    ("b", data.block_number)
    ("rt", data.real_ms)
    ("ct", data.cpu_ms)
    ("cm", data.current_mem)
    ("pm", data.peak_mem)
    ("sf", data.shm_free) );
}

void chain_plugin_impl_deleter::operator()( chain_plugin_impl* impl ) const
{
  delete impl;
}

} // detail


chain_plugin::chain_plugin(){}
chain_plugin::~chain_plugin(){}

database& chain_plugin::db() { return my->db; }
const hive::chain::database& chain_plugin::db() const { return my->db; }

const block_read_i& chain_plugin::block_reader() const
{
  // When other plugins are able to call this method, replay is complete (if required)
  // and default syncing block writer is being used.
  return my->default_block_writer->get_block_reader();
}

fc::microseconds chain_plugin::get_time_gap_to_live_sync( const fc::time_point_sec& head_block_time )
{
  return my->get_time_gap_to_live_sync( head_block_time );
}

hive::chain::blockchain_worker_thread_pool& chain_plugin::get_thread_pool()
{
  return my->thread_pool;
}

bfs::path chain_plugin::state_storage_dir() const
{
  return my->shared_memory_dir;
}

bfs::path chain_plugin::comment_storage_dir() const
{
  return my->comments_storage_path;
}

void chain_plugin::set_program_options(options_description& cli, options_description& cfg)
{
#ifdef USE_ALTERNATE_CHAIN_ID
  using hive::protocol::testnet_blockchain_configuration::configuration_data;
  /// Default initminer priv. key in non-mainnet builds.
  auto default_skeleton_privkey = configuration_data.get_default_initminer_private_key().key_to_wif();
#endif

  cfg.add_options()
      ("shared-file-dir", bpo::value<bfs::path>()->default_value("blockchain")->value_name("dir"), // NOLINT(clang-analyzer-optin.cplusplus.VirtualCall)
        "the location of the chain shared memory files (absolute path or relative to application data dir)")
      ("shared-file-size", bpo::value<string>()->default_value("7G"), "Size of the shared memory file. Default: 7G. If running with many plugins, increase this value to 11G.")
      ("comments-rocksdb-block-cache-size", bpo::value<string>()->default_value("1G"), "Capacity of the block cache shared by the column families of the RocksDB comment archive. Memory is taken as blocks are read, up to this limit, not reserved up front. From 1G up the archive keeps one bloom filter and a binary search index per file; smaller caches get partitioned index and filters, which cost more CPU per lookup but are not evicted and re-read as multi-megabyte blocks. Default: 1G.")
      ("comments-rocksdb-trace-dir", bpo::value<bfs::path>()->value_name("dir"), "Record the operations of the RocksDB comment archive with RocksDB's tracing, over the block range of comments-rocksdb-trace-blocks, for replaying them with db_bench (see doc/devs/rocksdb-trace-replay.md). The trace, a checkpoint of the archive where the trace starts and trace_info.json go into <dir>/COMMENT, which must not exist yet. Absolute path or relative to shared-file-dir; keep it on the file system of the archive, so the checkpoint hard links the archive's files instead of copying them. Off by default.")
      ("comments-rocksdb-trace-blocks", bpo::value<string>()->value_name("first-last"), "Block range traced into comments-rocksdb-trace-dir: the trace starts when the last irreversible block reaches <first> and ends when it reaches <last>, or when the node stops before that.")
      ("shared-file-full-threshold", bpo::value<uint16_t>()->default_value(0),
        "A 2 precision percentage (0-10000) that defines the threshold for when to autoscale the shared memory file: it grows once no single free block of (100% - threshold) of its size is left, which can happen well before that much memory is used when the free memory is fragmented. Setting this to 0 disables autoscaling. Recommended value for consensus node is 9500 (95%)." )
      ("shared-file-scale-rate", bpo::value<uint16_t>()->default_value(0),
        "A 2 precision percentage (0-10000) that defines how quickly to scale the shared memory file. When autoscaling occurs the file's size will be increased by this percent. Setting this to 0 disables autoscaling. Recommended value is between 1000-2000 (10-20%)" )
      ("checkpoint,c", bpo::value<vector<string>>()->composing(), "Pairs of [BLOCK_NUM,BLOCK_ID] that should be enforced as checkpoints.")
      ("flush-state-interval", bpo::value<uint32_t>(),
        "flush shared memory changes to disk every N blocks while syncing")
      ("flush-state-interval-live", bpo::value<uint32_t>()->default_value(1),
        "flush shared memory changes to disk every N blocks once the node is in live mode. 1 means after every block, so a crash leaves state at most one block behind. Raise it on slow or low energy devices that should not be woken up on every block")
      ("enable-block-log-compression", boost::program_options::value<bool>()->default_value(true), "Compress blocks using zstd as they're added to the block log" )
      ("enable-block-log-auto-fixing", boost::program_options::value<bool>()->default_value(true), "If enabled, corrupted block_log will try to fix itself automatically." )
      ("block-log-compression-level", bpo::value<int>()->default_value(15), "Block log zstd compression level 0 (fast, low compression) - 22 (slow, high compression)" )
      ("blockchain-thread-pool-size", bpo::value<uint32_t>()->default_value(8)->value_name("size"), "Number of worker threads used to pre-validate transactions and blocks")
      ("block-stats-report-type", bpo::value<string>()->default_value("FULL"), "Level of detail of block stat reports: NONE, MINIMAL, REGULAR, FULL. Default FULL (recommended for API nodes)." )
      ("block-stats-report-output", bpo::value<string>()->default_value("ILOG"), "Where to put block stat reports: DLOG, ILOG, NOTIFY, LOG_NOTIFY, JSONL. Default ILOG. JSONL puts output to block_stats.jsonl" )
#ifdef USE_ALTERNATE_CHAIN_ID
      ("alternate-chain-spec", boost::program_options::value<string>(), "Filepath for the alternate chain specification in JSON format")
#endif
      ("rc-stats-report-type", bpo::value<string>()->default_value( "REGULAR" ), "Level of detail of daily RC stat reports: NONE, MINIMAL, REGULAR, FULL. Default REGULAR." )
      ("rc-stats-report-output", bpo::value<string>()->default_value( "ILOG" ), "Where to put daily RC stat reports: DLOG, ILOG, NOTIFY, LOG_NOTIFY, JSONL. Default ILOG. JSONL puts output to rc_stats.jsonl" )
      ("block-log-split", bpo::value<int>()->default_value( 9999 ), "Whether the block log should be single file (-1), not used at all & keeping only head block in memory (0), or split into files each containing 1M blocks & keeping N full million latest blocks (N). Default 9999." )
      ("max-mempool-size", bpo::value<string>()->default_value( "100M" ), "Postponed transactions that exceed limit are dropped from pending. Setting 0 means only pending transactions that fit in reapplication window of 200ms will stay in mempool.")
      ("rc-flood-level", bpo::value<uint16_t>()->default_value( 20 ), "Number of full blocks that can be present in mempool before RC surcharge is applied. 0-65535. Default 20 (one minute of full blocks).")
      ("rc-flood-relay-percent", bpo::value<uint16_t>()->default_value( 75 ), "Percentage of the RC flood level (rc-flood-level + 1 full blocks of pending) beyond which the pending this node relayed "
       "keeps a transaction received from a p2p peer in pending without relaying it to other peers yet, unless it is a privileged witness transaction. Such held transactions are relayed, "
       "oldest first, each time a block makes pending reapply, while the relayed pending is within that level, unless they leave pending first. 1-65535. Default 75; from 100 up a "
       "transaction not relayed has paid the flood surcharge.")
      ("rc-flood-surcharge", bpo::value<uint16_t>()->default_value( HIVE_100_PERCENT ), "Multiplication factor for temporary extra RC cost charged for each block above flood level before transaction is allowed to enter and remain in pending. 0-10000. Default 10000 (100%).")
#ifdef USE_ALTERNATE_CHAIN_ID
      ("comment-archive", bpo::value<string>()->default_value("ROCKSDB"), "Type of comment archive to use: NONE means comments won't be archived, MEMORY keeps archived comments in memory, ROCKSDB stores them in RocksDB. Default: ROCKSDB")
#endif
      ;
  cli.add_options()
      ("replay-blockchain", bpo::bool_switch()->default_value(false), "clear chain database and replay all blocks" )
      ("resync-blockchain", bpo::bool_switch()->default_value(false), "clear chain database and block log" )
      ("stop-at-block", bpo::value<uint32_t>(), "Stop after reaching given block number")
      ("exit-at-block", bpo::value<uint32_t>(), "Same as --stop-at-block, but also exit the application")
      ("exit-before-sync", bpo::bool_switch()->default_value(false), "Exits before starting sync, handy for dumping snapshot without starting replay")
      ("force-replay", bpo::bool_switch()->default_value(false), "Before replaying clean all old files. If specifed, `--replay-blockchain` flag is implied")
      ("validate-during-replay", bpo::bool_switch()->default_value(false), "Runs all validations that are normally turned off during replay")
      ("validate-operations-during-replay", bpo::bool_switch()->default_value(false), "Runs validation of operations during replay, but leaves signatures, authorities and the other checks skipped as in an ordinary replay. Cannot be used with --validate-during-replay")
      ("advanced-benchmark", "Measure execution time of evaluators, automatic processing and plugin reactions to notifications. Times collected since start are written to " ADVANCED_BENCHMARK_FILE_NAME " in data dir every set-benchmark-interval blocks and at the end of each phase (replay, sync, live).")
      ("set-benchmark-interval", bpo::value<uint32_t>(), "Print time and memory usage every given number of blocks")
      ("dump-memory-details", bpo::bool_switch()->default_value(false), "Dump database objects memory usage info to " BENCHMARK_FILE_NAME " in data dir, one json record per line: every set-benchmark-interval blocks and summary at the end of each phase (initial, replay, sync, live).")
      ("check-locks", bpo::bool_switch()->default_value(false), "Check correctness of chainbase locking" )
      ("validate-database-invariants", bpo::bool_switch()->default_value(false), "Validate all supply invariants check out" )
      ("comments-rocksdb-path", bpo::value<bfs::path>()->default_value("comments-rocksdb-storage"), "the location of the comments data files" )
#ifdef USE_ALTERNATE_CHAIN_ID
      ("chain-id", bpo::value< std::string >()->default_value( HIVE_CHAIN_ID ), "chain ID to connect to")
      ("skeleton-key", bpo::value< std::string >()->default_value(default_skeleton_privkey), "WIF PRIVATE key to be used as skeleton key for all accounts")
#endif
      ("force-live-sync", bpo::bool_switch()->default_value(false), "Force node to enter live sync immediately, bypassing time gap check (for testing only)")
      ;
}

void chain_plugin::plugin_initialize(const variables_map& options)
{ try {
  my.reset( new detail::chain_plugin_impl( get_app() ) );

  my->block_log_split = options.at( "block-log-split" ).as< int >();
  std::string block_storage_description( "single block in memory" );
  if( my->block_log_split < 0 ) 
    block_storage_description = "legacy monolithic file";
  else if( my->block_log_split > 0 )
    block_storage_description = "split into multiple files";
  ilog("Block storage is configured to be ${bsd} (${bls}).",
    ("bsd", block_storage_description)("bls", my->block_log_split));
  my->block_storage = block_storage_i::create_storage( my->block_log_split, get_app(), my->thread_pool );
  my->default_block_writer = 
    std::make_unique< sync_block_writer >( *( my->block_storage.get() ), my->db, get_app() );

  get_app().setup_notifications(options);
  my->shared_memory_dir = get_app().data_dir() / "blockchain";

  if( options.count("shared-file-dir") )
  {
    auto sfd = options.at("shared-file-dir").as<bfs::path>();
    if(sfd.is_relative())
      my->shared_memory_dir = get_app().data_dir() / sfd;
    else
      my->shared_memory_dir = sfd;
  }

  my->comments_storage_path = my->shared_memory_dir / "comments-rocksdb-storage";

  if( options.count( "comments-rocksdb-path" ) )
  {
    auto crp = options.at( "comments-rocksdb-path" ).as<bfs::path>();
    if( crp.is_relative() )
      my->comments_storage_path = my->shared_memory_dir / crp;
    else
      my->comments_storage_path = crp;
  }

  my->comments_block_cache_size = fc::parse_size( options.at( "comments-rocksdb-block-cache-size" ).as< string >() );

  FC_ASSERT( options.count( "comments-rocksdb-trace-dir" ) == options.count( "comments-rocksdb-trace-blocks" ),
    "comments-rocksdb-trace-dir and comments-rocksdb-trace-blocks go together: set both or neither" );
  if( options.count( "comments-rocksdb-trace-dir" ) )
  {
    auto trace_dir = options.at( "comments-rocksdb-trace-dir" ).as<bfs::path>();
    my->comments_trace.dir = trace_dir.is_relative() ? my->shared_memory_dir / trace_dir : trace_dir;
    std::tie( my->comments_trace.first_block, my->comments_trace.last_block ) =
      detail::parse_block_range( options.at( "comments-rocksdb-trace-blocks" ).as< string >() );
  }

  std::string comment_archive_type_str( "ROCKSDB" );
  if( options.count( "comment-archive" ) )
    comment_archive_type_str = options.at( "comment-archive" ).as<std::string>();
  if( comment_archive_type_str == "NONE" )
    my->comment_archive_choice = detail::chain_plugin_impl::comment_archive_type::NONE;
  else if( comment_archive_type_str == "MEMORY" )
    my->comment_archive_choice = detail::chain_plugin_impl::comment_archive_type::MEMORY;
  else if( comment_archive_type_str == "ROCKSDB" )
    my->comment_archive_choice = detail::chain_plugin_impl::comment_archive_type::ROCKSDB;
  else
    FC_THROW_EXCEPTION( fc::parse_error_exception, "Unknown comment archive type" );
  FC_ASSERT( !my->comments_trace.enabled() || my->comment_archive_choice == detail::chain_plugin_impl::comment_archive_type::ROCKSDB,
    "comments-rocksdb-trace-dir needs the ROCKSDB comment archive" );

  my->shared_memory_size = fc::parse_size( options.at( "shared-file-size" ).as< string >() );

  if( options.count( "shared-file-full-threshold" ) )
    my->shared_file_full_threshold = options.at( "shared-file-full-threshold" ).as< uint16_t >();

  if( options.count( "shared-file-scale-rate" ) )
    my->shared_file_scale_rate = options.at( "shared-file-scale-rate" ).as< uint16_t >();

  my->force_replay        = options.count( "force-replay" ) ? options.at( "force-replay" ).as<bool>() : false;
  my->validate_during_replay =
    options.count( "validate-during-replay" ) ? options.at( "validate-during-replay" ).as<bool>() : false;
  my->validate_operations_during_replay = options.count( "validate-operations-during-replay" ) ?
    options.at( "validate-operations-during-replay" ).as<bool>() : false;
  FC_ASSERT( !( my->validate_during_replay && my->validate_operations_during_replay ),
    "--validate-during-replay and --validate-operations-during-replay cannot be used together" );
  my->replay              = options.at( "replay-blockchain").as<bool>() || my->force_replay;
  my->resync              = options.at( "resync-blockchain").as<bool>();
  my->stop_at_block       = options.count( "stop-at-block" ) ? options.at( "stop-at-block" ).as<uint32_t>() : 0;
  my->exit_at_block       = options.count( "exit-at-block" ) ? options.at( "exit-at-block" ).as<uint32_t>() : 0;
  my->exit_before_sync    = options.count( "exit-before-sync" ) ? options.at( "exit-before-sync" ).as<bool>() : false;
  my->benchmark_interval  =
    options.count( "set-benchmark-interval" ) ? options.at( "set-benchmark-interval" ).as<uint32_t>() : 0;
  my->check_locks         = options.at( "check-locks" ).as< bool >();
  my->validate_invariants = options.at( "validate-database-invariants" ).as<bool>();
  my->dump_memory_details = options.at( "dump-memory-details" ).as<bool>();
  my->enable_block_log_compression = options.at( "enable-block-log-compression" ).as<bool>();
  my->enable_block_log_auto_fixing = options.at( "enable-block-log-auto-fixing" ).as<bool>();
  my->block_log_compression_level = options.at( "block-log-compression-level" ).as<int>();
  my->force_live_sync = options.at( "force-live-sync" ).as<bool>();

  FC_ASSERT(!(my->exit_at_block && my->stop_at_block), "--exit-at-block and --stop-at-block cannot be used together" );

  if (my->exit_at_block)
  {
    my->stop_at_block = my->exit_at_block;
  }
  if (my->stop_at_block)
  {
    my->stop_replay_at = my->stop_at_block;
  }

  if( options.count( "load-snapshot" ) )
    my->load_snapshot_name = options.at( "load-snapshot" ).as< std::string >();
  if( options.count( "load-snapshot-if-no-state" ) )
    my->load_snapshot_if_no_state_name = options.at( "load-snapshot-if-no-state" ).as< std::string >();

  if (options.count("dump-snapshot"))
    my->dump_snapshot = true;

  if( options.count( "flush-state-interval" ) )
    my->flush_interval = options.at( "flush-state-interval" ).as<uint32_t>();
  else
    my->flush_interval = 10000;

  my->live_flush_interval = options.at( "flush-state-interval-live" ).as<uint32_t>();

  if( options.count( "checkpoint" ) )
  {
    auto cps = options.at( "checkpoint" ).as<vector<string>>();
    my->checkpoints.reserve( cps.size() );
    for( const auto& cp : cps )
    {
      auto item = fc::json::from_string( cp, fc::json::format_validation_mode::full ).as<std::pair<uint32_t, block_id_type>>();
      uint32_t num_from_id = block_header::num_from_id( item.second );
      FC_ASSERT( item.first == num_from_id, "Invalid checkpoint specification, block number (${n}) does not match number embedded in block id (${i})",
        ( "n", item.first )( "i", num_from_id ) );
      auto it = my->checkpoints.find( item.first );
      if( it != my->checkpoints.end() )
      {
        FC_ASSERT( it->second == item.second, "Conflicting checkpoint specification: ${i1} vs ${i2} for block ${n}",
          ( "i1", it->second )( "i2", item.second )( "n", it->first ) );
        wlog( "Duplicate checkpoint specification [${n},${i}]", ( "n", it->first )( "i", it->second ) );
      }
      my->checkpoints[ item.first ] = item.second;
    }
  }

  my->benchmark_is_enabled = (options.count( "advanced-benchmark" ) != 0);

  if( options.count( "statsd-record-on-replay" ) )
  {
    my->statsd_on_replay = options.at( "statsd-record-on-replay" ).as< bool >();
  }

#ifdef USE_ALTERNATE_CHAIN_ID
  if( options.count( "chain-id" ) )
  {
    auto chain_id_str = options.at("chain-id").as< std::string >();

    try
    {
      my->db.set_chain_id( chain_id_type( chain_id_str) );
    }
    catch( const fc::exception& )
    {
      FC_ASSERT( false, "Could not parse chain_id as hex string. Chain ID String: ${s}", ("s", chain_id_str) );
    }

    if(options.count("skeleton-key"))
    {

      const std::string& wif_key = options.at("skeleton-key").as<std::string>();

      wlog("Setting custom skeleton key: ${sk}", ("sk", wif_key));

      fc::optional<fc::ecc::private_key> skeleton_key = fc::ecc::private_key::wif_to_key(wif_key);
      FC_ASSERT(skeleton_key.valid(), "unable to parse passed skeletpn key: ${sk}", ("sk", wif_key));

      configuration_data.set_skeleton_key(*skeleton_key);
    }

  }

  if( options.count( "alternate-chain-spec" ) )
  {
    using hive::protocol::testnet_blockchain_configuration::hardfork_schedule_item_t;

    fc::variant alternate_chain_spec = fc::json::from_file( options["alternate-chain-spec"].as< string >(), fc::json::format_validation_mode::full );

    idump((alternate_chain_spec));

    {
      uint64_t hive = 0, hbd = 0, to_vest = 0;
      // default value somewhat close to mainnet - won't have any impact if to_vest remains zero
      // see comment for configuration::set_initial_asset_supply to see why the price looks so weird
      VEST_price vest_price( 1800, 1'000 );
      bool set = false;

      if( alternate_chain_spec.get_object().contains("init_supply") )
      {
        set = true;
        hive = alternate_chain_spec["init_supply"].as< uint64_t >();
      }
      if( alternate_chain_spec.get_object().contains("hbd_init_supply") )
      {
        set = true;
        hbd = alternate_chain_spec["hbd_init_supply"].as< uint64_t >();
      }
      if( alternate_chain_spec.get_object().contains( "initial_vesting" ) )
      {
        set = true;

        fc::variant initial_vesting = alternate_chain_spec[ "initial_vesting" ];
        FC_ASSERT( initial_vesting.get_object().contains( "hive_amount" ) );
        FC_ASSERT( initial_vesting.get_object().contains( "vests_per_hive" ) );

        to_vest = initial_vesting[ "hive_amount" ].as< uint64_t >();
        uint64_t vests_per_hive = initial_vesting[ "vests_per_hive" ].as< uint64_t >();

        vest_price = VEST_price( vests_per_hive, 1'000 ); // see comment for configuration::set_initial_asset_supply
      }

      if( set )
        configuration_data.set_initial_asset_supply( HIVE_asset( hive ), HBD_asset( hbd ), HIVE_asset( to_vest ), vest_price );
    }

    if( alternate_chain_spec.get_object().contains("min_root_comment_interval") )
      configuration_data.min_root_comment_interval = fc::seconds( alternate_chain_spec["min_root_comment_interval"].as< uint64_t >() );

    if( alternate_chain_spec.get_object().contains("min_reply_interval") )
      configuration_data.min_reply_interval = fc::seconds( alternate_chain_spec["min_reply_interval"].as< uint64_t >() );

    if( alternate_chain_spec.get_object().contains("min_comment_edit_interval") )
      configuration_data.min_comment_edit_interval = fc::seconds( alternate_chain_spec["min_comment_edit_interval"].as< uint64_t >() );

    if( alternate_chain_spec.get_object().contains("custom_op_block_limit") )
      configuration_data.custom_op_block_limit = alternate_chain_spec["custom_op_block_limit"].as< uint64_t >();

    if( alternate_chain_spec.get_object().contains( "generate_missed_block_operations" ) )
      configuration_data.set_generate_missed_block_operations( alternate_chain_spec[ "generate_missed_block_operations" ].as< bool >() );

    if ( alternate_chain_spec.get_object().contains( "hive_owner_update_limit" ))
      configuration_data.set_hive_owner_update_limit( alternate_chain_spec["hive_owner_update_limit"].as< uint16_t >() );

    if ( alternate_chain_spec.get_object().contains( "hf_21_stall_block" ) )
      configuration_data.hf_21_stall_block = alternate_chain_spec[ "hf_21_stall_block" ].as< uint32_t >();

#ifdef IS_TEST_NET
    // limit of the price feed check, fixed in code on mainnet (see hive_evaluator.cpp), settable here for tests
    if( alternate_chain_spec.get_object().contains( "max_feed_deviation_from_median" ) )
      configuration_data.set_max_feed_deviation_from_median( alternate_chain_spec[ "max_feed_deviation_from_median" ].as< uint32_t >() );
#endif

    std::vector< string > init_witnesses;
    if( alternate_chain_spec.get_object().contains("init_witnesses") )
      init_witnesses = alternate_chain_spec["init_witnesses"].as< std::vector< string > >();

    for( const auto& wit : init_witnesses )
      hive::protocol::validate_account_name( wit );

    std::vector< hardfork_schedule_item_t > result_hardforks;

    FC_ASSERT( alternate_chain_spec.get_object().contains( "hardfork_schedule" ) );
    auto hardfork_schedule = alternate_chain_spec[ "hardfork_schedule" ].as< std::vector< hardfork_schedule_item_t > >();
    // we could allow skipping hardfork_schedule, but we'd need to decide what it means:
    // - "don't change hardfork timestamps at all" would be most natural, but not very useful
    // - "activate all hardforks in first block" is a useful alternative, but that could be achieved by other means,
    //   for example, by allowing -1 as indicator of "latest hardfork"
    FC_ASSERT( hardfork_schedule.size(), "At least one hardfork should be provided in the hardfork_schedule", ("hardfork_schedule", alternate_chain_spec["hardfork_schedule"]) );

    bool is_sorted_hardfork = std::is_sorted(hardfork_schedule.begin(), hardfork_schedule.end(), [&](const auto& __lhs, const auto& __rhs){
      return __lhs.hardfork < __rhs.hardfork;
    });

    bool is_sorted_block_num = std::is_sorted(hardfork_schedule.begin(), hardfork_schedule.end(), [&](const auto& __lhs, const auto& __rhs){
      return __lhs.block_num < __rhs.block_num;
    });

    FC_ASSERT( is_sorted_hardfork && is_sorted_block_num, "hardfork schedule objects should be ascending in hardfork and block numbers", ("hardfork_schedule", alternate_chain_spec["hardfork_schedule"]) );

    for(uint32_t i = 0, j = 0; i < HIVE_NUM_HARDFORKS; ++i)
    {
      FC_ASSERT( hardfork_schedule[j].hardfork > 0, "You cannot specify the hardfork 0 block. Use 'genesis_time' option instead" );
      FC_ASSERT( hardfork_schedule[j].hardfork <= HIVE_NUM_HARDFORKS, "You are not allowed to specify future hardfork times" );

      if( i + 1 > hardfork_schedule[j].hardfork )
        ++j;

      if( j == hardfork_schedule.size() )
        break;

      result_hardforks.emplace_back(hardfork_schedule_item_t{ i + 1, hardfork_schedule[j].block_num });
    }

    // note that we cannot substitute 'now' for missing 'genesis_time', because caller has to give the same configuration
    // every time node is restarted and 'now' would be different each time; that's why this option is required
    FC_ASSERT( alternate_chain_spec.get_object().contains( "genesis_time" ) );
    uint32_t genesis_time = alternate_chain_spec[ "genesis_time" ].as< uint32_t >();

    configuration_data.set_hardfork_schedule( fc::time_point_sec( genesis_time ), result_hardforks );
    configuration_data.set_init_witnesses( init_witnesses );
  }
#endif
  uint32_t blockchain_thread_pool_size = options.at("blockchain-thread-pool-size").as<uint32_t>();
  get_thread_pool().set_thread_pool_size(blockchain_thread_pool_size);

  if (my->validate_during_replay)
    get_thread_pool().set_validate_during_replay();
  if (my->validate_operations_during_replay)
    get_thread_pool().set_validate_operations_during_replay();


  block_flow_control::set_auto_report(options.at("block-stats-report-type").as<std::string>(),
                                      options.at("block-stats-report-output").as<std::string>());
  resource_credits::set_auto_report(options.at("rc-stats-report-type").as<std::string>(),
                                    options.at("rc-stats-report-output").as<std::string>());
  resource_credits::set_flood_limiters(options.at("rc-flood-level").as<uint16_t>(),
                                       options.at("rc-flood-surcharge").as<uint16_t>());
  my->flood_relay_percent = options.at( "rc-flood-relay-percent" ).as<uint16_t>();
  FC_ASSERT( my->flood_relay_percent > 0, "rc-flood-relay-percent has to be between 1 and 65535" );

  if(my->benchmark_interval > 0)
  {
    my->dumper_post_apply_block = db().add_post_apply_block_handler([&](const hive::chain::block_notification& note) noexcept {
      const uint32_t current_block_number = note.block_num;
      if( my->benchmark_interval && ( current_block_number % my->benchmark_interval == 0 ) )
      {
        const hive::utilities::benchmark_dumper::measurement& measure =
          my->dumper.measure( current_block_number, my->get_stat_details );

        ilog( "Performance report at block ${n}. Elapsed time: ${rt} ms (real), ${ct} ms (cpu). Memory usage: ${cm} (current), ${pm} (peak) kilobytes. Free space in SHM: ${sf} kilobytes.",
          ("n", current_block_number)
          ("rt", measure.real_ms)
          ("ct", measure.cpu_ms)
          ("cm", measure.current_mem)
          ("pm", measure.peak_mem)
          ("sf", measure.shm_free) );

        get_app().notify_information("hived_benchmark", "multiindex_stats", fc::variant{measure});

        if( my->benchmark_is_enabled )
          db().get_benchmark_dumper().dump( current_block_number );
      }
    }, *this, 0);
  }

  my->max_mempool_size = fc::parse_size( options.at( "max-mempool-size" ).as< string >() );

} FC_LOG_AND_RETHROW() }

void chain_plugin::plugin_startup()
{
  ilog("Chain plugin initialization...");

  // After initial_settings(), so that a refusal leaves the database in a state it can be shut down from.
  my->initial_settings();
  my->decide_snapshot_load();

  ilog("Database opening...");
  my->open();

  my->prepare_work( get_state() == appbase::abstract_plugin::started );

  bool start = false;
  bool force_replay_after_snapshot_loading = false;

  if (my->load_snapshot)
  {
    ilog("Looking for load snapshot processing requests...");
    my->process_snapshot_load_request();
  }
  else if( my->resume_replay_after_snapshot_load )
  {
    my->db.set_snapshot_loaded();
  }
  else if( !my->load_snapshot_if_no_state_name.empty() )
  {
    my->log_newer_snapshot();
  }

  if( not my->replay )
  {
    ilog( "Consistency data checking..." );
    my->check_data_consistency( my->default_block_writer->get_block_reader() );
    start = true;
    if( my->db.get_snapshot_loaded() )
      force_replay_after_snapshot_loading = true; //Replaying is forced, because after snapshot loading, node should work in synchronization mode.
  }

  // state is opened (and possibly loaded from snapshot), but no block was applied to it yet
  my->dump_benchmark_summary( summary_type::initial );

  if( !my->checkpoints.empty() )
  {
    // log something to let the node operator know that checkpoints are in force
    ilog( "Checkpoints enabled, blocks will be subject to reduced validation until final checkpoint [${block_num},${block_id}]",
      ( "block_num", my->checkpoints.rbegin()->first )( "block_id", my->checkpoints.rbegin()->second ) );
  }

  if( my->replay || force_replay_after_snapshot_loading )
  {
    std::shared_ptr< block_write_i > reindex_block_writer =
      std::make_shared< irreversible_block_writer >( *( my->block_storage.get() ) );
    ilog( "Replaying..." );
    start = !my->start_replay_processing( reindex_block_writer, get_thread_pool() );
  }

  my->finish_snapshot_load();

  if (my->dump_snapshot)
  {
    ilog("Looking for dump snapshot processing requests ...");
    my->process_snapshot_dump_request();
  }

  if( start )
  {
    if( my->stop_at_block > 0 && my->db.head_block_num() >= my->stop_at_block )
      disable_p2p( false );

    std::string str = (my->replay || force_replay_after_snapshot_loading) ? " after replaying" : "";

    if( my->is_work_enabled )
    {
      if( my->is_p2p_enabled )
        ilog( "P2P enabling${str}...", ( str ) );
      else
        ilog( "P2P is disabled${str}. Starting writer loop in API mode.", ( str ) );
      my->allow_syncing = true;
    }
    else
    {
      assert( !my->is_p2p_enabled );
      ilog( "P2P is disabled${str}.", ( str ) );
      // Only reopen for writing if we might actually write new blocks
      if( my->stop_at_block == 0 || my->db.head_block_num() < my->stop_at_block )
      {
        my->block_storage->reopen_for_writing();
      }
    }
  }

  ilog("Chain plugin initialization finished...");
}

void chain_plugin::plugin_finalize_startup()
{
  if( my->allow_syncing )
    my->work();
}

void chain_plugin::plugin_shutdown()
{
  ilog("closing chain database");
  get_thread_pool().shutdown();
  my->stop_write_processing();
  my->db.close();
  my->default_block_writer->close();
  my->block_storage->close_storage();

  ilog("database closed successfully");
  get_app().notify_status("finished syncing");
}

void chain_plugin::register_snapshot_provider(state_snapshot_provider& provider)
{
  my->register_snapshot_provider(provider);
}

bool chain_plugin::startup_refused() const
{
  return my->startup_refused;
}

void chain_plugin::report_state_options( const string& plugin_name, const fc::variant_object& opts )
{
  my->loaded_plugins.push_back( plugin_name );
  my->plugin_state_opts( opts );
}

void chain_plugin::connection_count_changed(uint32_t peer_count)
{
  my->peer_count = peer_count;
  fc_wlog(fc::logger::get("default"),"peer_count changed: ${peer_count}",(peer_count));
}

bool chain_plugin::accept_block( const std::shared_ptr< p2p_block_flow_control >& block_ctrl, bool currently_syncing )
{
  const full_block_type* full_block = block_ctrl->get_full_block().get();
  const signed_block& block = full_block->get_block();
  if( my->sync_progress )
  {
    my->sync_progress->total_block_size += full_block->get_uncompressed_block_size();
    my->sync_progress->total_tx_count += block.transactions.size();
  }
  if (currently_syncing && block.block_num() % 10000 == 0)
  {
    fc::time_point now = fc::time_point::now();
    if (my->sync_progress)
    {
      fc::microseconds duration = now - my->sync_progress->last_myriad_time;
      float microseconds_per_block = (float)duration.count() / 10000.f;
      std::ostringstream microseconds_per_block_stream;
      microseconds_per_block_stream << std::setprecision(2) << std::fixed << microseconds_per_block;
      ilog("Syncing Blockchain --- Got block: #${n} time: ${t} producer: ${p} --- ${microseconds_per_block}us/block, avg. size ${s}, avg. tx count ${c}",
           ("t", block.timestamp)("n", block.block_num())("p", block.witness)("microseconds_per_block", microseconds_per_block_stream.str())
           ("s", (my->sync_progress->total_block_size+5000)/10000)("c", (my->sync_progress->total_tx_count+5000)/10000));
    }
    else
    {
      ilog("Syncing Blockchain --- Got block: #${n} time: ${t} producer: ${p}",
           ("t", block.timestamp)("n", block.block_num())("p", block.witness));
    }
#define DISPLAY_SYNC_SPEED
#ifdef DISPLAY_SYNC_SPEED
    my->sync_progress = detail::chain_plugin_impl::sync_progress_data{ now, 0, 0 };
#endif
  }

  check_time_in_block(block);

  auto cxt = std::make_shared< write_context >();
  cxt->req_ptr = block_ctrl;
  static int call_count = 0;
  call_count++;
  BOOST_SCOPE_EXIT(&call_count) {
    --call_count;
    fc_dlog(fc::logger::get("chainlock"), "<-- accept_block_calls_in_progress: ${call_count}", (call_count));
  } BOOST_SCOPE_EXIT_END

  fc_dlog(fc::logger::get("chainlock"), "--> fc accept_block_calls_in_progress: ${call_count}", (call_count));
  fc::promise<void>::ptr accept_block_promise = fc::promise<void>::create("accept_block");
  fc::future<void> accept_block_future(accept_block_promise);
  block_ctrl->attach_promise( accept_block_promise );
  my->add_to_priority_write_queue( cxt );
  if( is_finished_write_processing() )
    FC_THROW_EXCEPTION( fc::canceled_exception, "Interrupt request occured during a block accepting");
  else
    accept_block_future.wait();

  block_ctrl->rethrow_if_exception();

  return block_ctrl->forked();
}

void chain_plugin::accept_transaction( const std::shared_ptr<full_transaction_type>& full_transaction, const lock_type lock /* = lock_type::boost */  )
{
  auto tx_ctrl = std::make_shared<transaction_flow_control>( full_transaction );
  tx_ctrl->set_submitted_by_api();
  auto cxt = std::make_shared< write_context >();
  cxt->req_ptr = tx_ctrl;
  static std::atomic_int call_count = 0;
  call_count++;
  BOOST_SCOPE_EXIT(&call_count) {
    --call_count;
    fc_dlog(fc::logger::get("chainlock"), "<-- accept_transaction_calls_in_progress: ${call_count}", (call_count.load()));
  } BOOST_SCOPE_EXIT_END

  if (lock == lock_type::boost)
  {
    fc_dlog(fc::logger::get("chainlock"), "--> boost accept_transaction_calls_in_progress: ${call_count}", (call_count.load()));
    std::shared_ptr<boost::promise<void>> accept_transaction_promise = std::make_shared<boost::promise<void>>();
    boost::unique_future<void> accept_transaction_future(accept_transaction_promise->get_future());
    tx_ctrl->attach_promise( accept_transaction_promise );
    my->add_to_transaction_write_queue( cxt, *tx_ctrl );
    if( is_finished_write_processing() )
      FC_THROW_EXCEPTION( fc::canceled_exception, "Interrupt request occured a transaction accepting");
    else
      accept_transaction_future.get();
  }
  else
  {
    fc_dlog(fc::logger::get("chainlock"), "--> fc accept_transaction_calls_in_progress: ${call_count}", (call_count.load()));
    fc::promise<void>::ptr accept_transaction_promise = fc::promise<void>::create("accept_transaction");
    fc::future<void> accept_transaction_future(accept_transaction_promise);
    tx_ctrl->attach_promise( accept_transaction_promise );
    my->add_to_transaction_write_queue( cxt, *tx_ctrl );
    if( is_finished_write_processing() )
      FC_THROW_EXCEPTION( fc::canceled_exception, "Interrupt request occured a transaction accepting");
    else
      accept_transaction_future.wait();
  }

  tx_ctrl->rethrow_if_exception();
  // a caller that broadcasts what it submitted would otherwise spread an approval that changes nothing; a peer's is
  // dropped quietly instead (p2p_plugin)
  if( tx_ctrl->was_ignored() )
  {
    const auto& approval = full_transaction->get_transaction().operations.front().get< hive::protocol::witness_block_approve_operation >();
    FC_THROW_EXCEPTION( fc::assert_exception, "Fast-confirm from witness ${witness} for block #${block_num} was not recorded: the witness is not "
                        "on the schedule, the block is already irreversible, or an approval at least as new is recorded for the witness",
                        ("witness", approval.witness)("block_num", hive::protocol::block_header::num_from_id( approval.block_id )) );
  }
}

void chain_plugin::queue_transaction( const std::shared_ptr<transaction_flow_control>& trx_ctrl, const lock_type lock /* = lock_type::boost */ )
{
  auto cxt = std::make_shared< write_context >();
  cxt->req_ptr = trx_ctrl;

  if( lock == lock_type::boost )
  {
    std::shared_ptr<boost::promise<void>> queue_transaction_promise = std::make_shared<boost::promise<void>>();
    trx_ctrl->attach_promise( queue_transaction_promise );
    my->add_to_transaction_write_queue( cxt, *trx_ctrl );
  }
  else
  {
    fc::promise<void>::ptr queue_transaction_promise = fc::promise<void>::create( "queue_transaction" );
    trx_ctrl->attach_promise( queue_transaction_promise );
    my->add_to_transaction_write_queue( cxt, *trx_ctrl );
  }
}

namespace {

/// Throws fc::assert_exception unless @p full_transaction fits the limit database::process_non_fast_confirm_transaction()
/// applies, maximum_block_size - 256; no limit while @p maximum_block_size is not published yet (0)
void require_acceptable_api_transaction_size( const full_transaction_type& full_transaction, uint32_t maximum_block_size )
{
  if( maximum_block_size == 0 )
    return;
  const size_t trx_size = full_transaction.get_transaction_size();
  const size_t trx_size_limit = maximum_block_size > 256 ? maximum_block_size - 256 : 0;
  FC_ASSERT( trx_size <= trx_size_limit, "Transaction too large - size = ${trx_size}, limit ${trx_size_limit}",
             (trx_size)(trx_size_limit) );
}

} // namespace

void chain_plugin::determine_encoding_and_accept_transaction( full_transaction_ptr& result, const hive::protocol::signed_transaction& trx,
  std::function< void( bool hf26_auth_fail )> on_full_trx, const lock_type lock /* = lock_type::boost */)
{ try {
  // the only reason we'd be getting something in singed_transaction form is from the API, coming in as json.
  // A fast-confirm is refused by its shape before anything recovers a key, and is not given to the worker pool: its
  // one signature is checked only if the approval can change something (database::process_fast_confirm_transaction()).
  // A transaction with more signatures than its authorities can use, or larger than the chain takes, is refused before that too
  const bool fast_confirm = hive::chain::holds_block_approval( trx );
  result = full_transaction_type::create_from_signed_transaction( trx, hive::protocol::pack_type::hf26, true /* cache this transaction */);
  hive::chain::require_acceptable_fast_confirm_shape( *result );
  hive::chain::require_acceptable_pending_signature_count( *result );
  require_acceptable_api_transaction_size( *result, get_published_maximum_block_size() );
  on_full_trx( false );
  if( !fast_confirm )
    get_thread_pool().enqueue_work(result, blockchain_worker_thread_pool::data_source_type::standalone_transaction_received_from_api);
  try
  {
    accept_transaction(result, lock);
  }
  catch (const hive::protocol::transaction_auth_exception&)
  {
    on_full_trx( true );
    result = full_transaction_type::create_from_signed_transaction( trx, hive::protocol::pack_type::legacy, true /* cache this transaction */);
    hive::chain::require_acceptable_fast_confirm_shape( *result );
    require_acceptable_api_transaction_size( *result, get_published_maximum_block_size() );
    on_full_trx( false );
    if( !fast_confirm )
      get_thread_pool().enqueue_work(result, blockchain_worker_thread_pool::data_source_type::standalone_transaction_received_from_api);
    try
    {
      accept_transaction(result, lock);
    }
    catch (hive::protocol::transaction_auth_exception& legacy_e)
    {
      FC_RETHROW_EXCEPTION(legacy_e, error, "Transaction failed to validate using both new (hf26) and legacy serialization");
    }
  }
} FC_CAPTURE_AND_RETHROW() }

bool chain_plugin::push_transaction( const std::shared_ptr<full_transaction_type>& full_transaction, uint32_t skip, bool hold_unrelayed )
{
  return my->push_transaction( full_transaction, skip, hold_unrelayed );
}

/**
  * Push block "may fail" in which case every partial change is unwound.  After
  * push block is successful the block is appended to the chain database on disk.
  *
  * @return true if we switched forks as a result of this push.
  */
void chain_plugin::set_block_release_callback( std::function< void( const std::shared_ptr< full_block_type >& ) > release )
{
  my->default_block_writer->set_block_release_callback( std::move( release ) );
}

bool chain_plugin::is_unchecked_block( const block_id_type& id ) const
{
  return my->default_block_writer->is_unchecked_block( id );
}

bool chain_plugin::push_block( const block_flow_control& block_ctrl, uint32_t skip )
{
  return my->push_block( block_ctrl, skip );
}

void chain_plugin::push_generate_block_request( const std::shared_ptr< generate_block_flow_control >& generate_block_ctrl )
{
  auto cxt = std::make_shared< write_context >();
  cxt->req_ptr = generate_block_ctrl;

  std::shared_ptr<boost::promise<void>> generate_block_promise = std::make_shared<boost::promise<void>>();
  boost::unique_future<void> generate_block_future(generate_block_promise->get_future());
  generate_block_ctrl->attach_promise( generate_block_promise );
  my->add_to_priority_write_queue( cxt );
  if( is_finished_write_processing() )
    FC_THROW_EXCEPTION( fc::canceled_exception, "Interrupt request occured during a block generation");
  else
    generate_block_future.get();

  generate_block_ctrl->rethrow_if_exception();
}

void chain_plugin::queue_generate_block_request( const std::shared_ptr< generate_block_flow_control >& generate_block_ctrl )
{
  auto cxt = std::make_shared< write_context >();
  cxt->req_ptr = generate_block_ctrl;

  std::shared_ptr<boost::promise<void>> generate_block_promise = std::make_shared<boost::promise<void>>();
  generate_block_ctrl->attach_promise( generate_block_promise );
  my->add_to_priority_write_queue( cxt );
  if( is_finished_write_processing() )
    FC_THROW_EXCEPTION( fc::canceled_exception, "Interrupt request occured during a block generation");
}

int16_t chain_plugin::set_write_lock_hold_time( int16_t new_time )
{
  FC_ASSERT( get_state() == appbase::abstract_plugin::state::initialized,
    "Can only change write_lock_hold_time while chain_plugin is initialized." );

  int16_t old_time = my->write_lock_hold_time;
  my->write_lock_hold_time = new_time;
  return old_time;
}

void chain_plugin::check_time_in_block(const hive::chain::signed_block& block)
{
  const fc::time_point now = fc::time_point::now();
  const fc::time_point block_time(block.timestamp);
  const fc::time_point max_accept_time = now + fc::seconds(my->allow_future_time);
  FC_ASSERT(block_time <= max_accept_time, "Refusing to accept block that's too far in the future (> ${max_accept_time})", (max_accept_time));

  // A block that is only slightly ahead of our clock is not invalid, just early: either the
  // producer's clock is fast or ours is slow. Rejecting it would make the p2p layer treat the
  // peer that delivered it as having sent an invalid block and disconnect it, and it would let a
  // fast-clock witness's block be applied before the slot of the witness ahead of it has even
  // begun in real time, leapfrogging that (blameless) witness and charging it a missed block.
  // Instead, hold the block until it comes within block_accept_lead_time of our clock. If the
  // preceding witness's block arrives in the meantime it is applied first, and the early block
  // then lands as a same-height fork that nobody switches to.
  const fc::time_point release_time = block_time - my->block_accept_lead_time;
  if (release_time > now)
  {
    const uint32_t held_count = 1 + my->held_block_count.fetch_add(1, std::memory_order_relaxed);
    BOOST_SCOPE_EXIT(this_) {
      this_->my->held_block_count.fetch_sub(1, std::memory_order_relaxed);
    } BOOST_SCOPE_EXIT_END
    FC_ASSERT(held_count <= detail::chain_plugin_impl::max_held_blocks,
              "Refusing to accept block ahead of local clock: ${held_count} blocks are already being held for their timestamps",
              (held_count));

    const fc::microseconds hold_time = release_time - now;
    wlog("Block #${n} by ${w} has timestamp ${t}, ${ahead} ms ahead of local clock; holding it for ${hold} ms before applying",
         ("n", block.block_num())("w", block.witness)("t", block.timestamp)
         ("ahead", (block_time - now).count() / 1000)("hold", hold_time.count() / 1000));
    fc::usleep(hold_time);
    if (is_finished_write_processing())
      FC_THROW_EXCEPTION(fc::canceled_exception, "Interrupt request occurred while holding an early block");
  }
}

void chain_plugin::register_block_generator( const std::string& plugin_name, std::shared_ptr< abstract_block_producer > block_producer )
{
  FC_ASSERT( get_state() == appbase::abstract_plugin::state::initialized, "Can only register a block generator when the chain_plugin is initialized." );

  if ( my->block_generator )
    wlog( "Overriding a previously registered block generator by: ${registrant}", ("registrant", my->block_generator_registrant) );

  my->block_generator_registrant = plugin_name;
  my->block_generator = std::move( block_producer );
}

bool chain_plugin::is_p2p_enabled() const
{
  return my->is_p2p_enabled;
}

void chain_plugin::disable_p2p( bool also_disable_work ) const
{
  my->disable_p2p( also_disable_work );
}

void chain_plugin::finish_request()
{
  my->finish_request();
}

bool chain_plugin::is_finished_write_processing() const
{
  return my->finish.status.load();
}

bool chain_plugin::is_write_processing_started() const
{
  return my->finish.started.load();
}

uint64_t chain_plugin::get_published_pending_transactions_size() const
{
  return my->published_pending_tx_size.load( std::memory_order_relaxed );
}

uint64_t chain_plugin::get_published_relay_limit() const
{
  return my->published_relay_limit.load( std::memory_order_relaxed );
}

uint32_t chain_plugin::get_published_maximum_block_size() const
{
  return my->published_maximum_block_size.load( std::memory_order_relaxed );
}

} } } // namespace hive::plugins::chain
