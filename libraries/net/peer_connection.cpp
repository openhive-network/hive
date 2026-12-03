/*
 * Copyright (c) 2020-2026 Hive blockchain community contributors.
 * Hive is a decentralized, open-source blockchain project maintained by its community.
 *
 * Copyright (c) 2015 Cryptonomex, Inc., and contributors.
 *
 * The MIT License
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include <graphene/net/peer_connection.hpp>
#include <graphene/net/exceptions.hpp>
#include <graphene/net/config.hpp>
#include <hive/protocol/config.hpp>
#include <hive/chain/full_transaction.hpp>

#include <fc/thread/thread.hpp>

#include <boost/core/demangle.hpp>
#include <boost/scope_exit.hpp>

#include <algorithm>
#include <utility>

#ifdef DEFAULT_LOGGER
# undef DEFAULT_LOGGER
#endif
#define DEFAULT_LOGGER "p2p"

#ifndef NDEBUG
# define VERIFY_CORRECT_THREAD() assert(_thread->is_current())
#else
# define VERIFY_CORRECT_THREAD() do {} while (0)
#endif

namespace graphene { namespace net
  {
    // a transaction is at most the voted maximum_block_size - 256 bytes, and no witness vote exceeds HIVE_MAX_BLOCK_SIZE:
    // the largest one a peer may ask for fits in one message and may wait for room in its send queue
    static_assert(HIVE_MAX_BLOCK_SIZE - 256 <= MAX_MESSAGE_SIZE, "the largest transaction must fit in a message");
    static_assert(HIVE_MAX_BLOCK_SIZE - 256 <= GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER,
                  "the largest transaction must be able to wait for room in the send queue");

    namespace
    {
      /// whether @p m, an item_ids_inventory_message or a fetch_items_message, lists items of @p item_type
      bool lists_items_of_type(const message& m, uint32_t item_type)
      {
        // item_type is the first field of both messages
        uint32_t listed_item_type = 0;
        if (m.data.size() < sizeof(listed_item_type))
          return false;
        memcpy(&listed_item_type, m.data.data(), sizeof(listed_item_type));
        return listed_item_type == item_type;
      }

      /// transactions, and the inventories and fetch requests that relay them; everything else (blocks and
      /// their inventories, sync and connection control) is written without waiting for a batch to grow
      bool is_transaction_traffic(const message& m)
      {
        if (m.msg_type == trx_message_type)
          return true;
        if (m.msg_type != item_ids_inventory_message_type && m.msg_type != fetch_items_message_type)
          return false;
        return lists_items_of_type(m, trx_message_type);
      }

      bool is_transaction_inventory(const message& m)
      {
        return m.msg_type == item_ids_inventory_message_type && lists_items_of_type(m, trx_message_type);
      }

      /// blocks and their inventories, which are queued ahead of transaction traffic
      bool is_block_traffic(const message& m)
      {
        if (m.msg_type == block_message_type || m.msg_type == compressed_block_message_type)
          return true;
        return m.msg_type == item_ids_inventory_message_type && lists_items_of_type(m, block_message_type);
      }

      /// the size in the send queue of an item_ids_inventory_message listing @p count items, its overhead included
      size_t inventory_size_in_queue(size_t count)
      {
        return GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES + sizeof(uint32_t) +
               fc::raw::pack_size(fc::unsigned_int(static_cast<uint32_t>(count))) + count * sizeof(item_hash_t);
      }

      /// how many items, up to @p at_most, an item_ids_inventory_message may list to take no more than @p room in the send queue
      size_t inventory_ids_fitting(size_t room, size_t at_most)
      {
        // the count's encoding is no longer for fewer items
        const size_t overhead = inventory_size_in_queue(at_most) - at_most * sizeof(item_hash_t);
        return room <= overhead ? 0 : std::min(at_most, (room - overhead) / sizeof(item_hash_t));
      }
    }

    message_to_write peer_connection::queued_message::get_message_to_write(peer_connection_delegate* node, peer_connection* peer,
                                                                          std::deque<message>& built_messages)
    {
      const message& built_message = built_messages.emplace_back(get_message(node, peer));
      return message_to_write{built_message, built_message.data.data()};
    }

    void peer_connection::real_queued_message::patch_send_time()
    {
      if (message_send_time_field_offset != (size_t)-1)
      {
        // patch the current time into the message.  Since this operates on the packed version of the structure,
        // it won't work for anything after a variable-length field
        std::vector<char> packed_current_time = fc::raw::pack_to_vector(fc::time_point::now());
        assert(message_send_time_field_offset + packed_current_time.size() <= message_to_send.data.size());
        memcpy(message_to_send.data.data() + message_send_time_field_offset,
               packed_current_time.data(), packed_current_time.size());
      }
    }
    message peer_connection::real_queued_message::get_message(peer_connection_delegate*, peer_connection*)
    {
      patch_send_time();
      return message_to_send;
    }
    message_to_write peer_connection::real_queued_message::get_message_to_write(peer_connection_delegate*, peer_connection*,
                                                                                std::deque<message>&)
    {
      patch_send_time();
      return message_to_write{message_to_send, message_to_send.data.data()};
    }
    size_t peer_connection::real_queued_message::get_size_in_queue()
    {
      return message_to_send.data.size();
    }

    peer_connection::queued_transaction_message::queued_transaction_message(const std::shared_ptr<full_transaction_type>& full_transaction) :
      full_transaction(full_transaction)
    {
      FC_ASSERT(full_transaction, "Can't send a transaction_message when we don't have the full_transaction");
      may_wait_for_batch = true;
    }
    message peer_connection::queued_transaction_message::get_message(peer_connection_delegate*, peer_connection*)
    {
      return trx_message(full_transaction);
    }
    message_to_write peer_connection::queued_transaction_message::get_message_to_write(peer_connection_delegate*, peer_connection*,
                                                                                       std::deque<message>&)
    {
      // the same header and payload message(const trx_message&) builds, without copying the payload
      const hive::chain::serialized_transaction_data& serialized_transaction = full_transaction->get_serialized_transaction();
      message_to_write transaction_to_write;
      transaction_to_write.header.msg_type = trx_message::type;
      transaction_to_write.header.size = (uint32_t)full_transaction->get_transaction_size();
      transaction_to_write.payload = serialized_transaction.begin;
      return transaction_to_write;
    }
    size_t peer_connection::queued_transaction_message::get_size_in_queue()
    {
      // the payload is shared, but counting its size keeps the queue limit and the full-batch flush the same
      // as for a transaction queued as a copy
      return full_transaction->get_transaction_size();
    }
    message peer_connection::virtual_queued_block_message::get_message(peer_connection_delegate* node, peer_connection* peer)
    {
      prepare(node, peer);
      if (!full_block)
        return item_not_available_message(item_id(block_message_type, requested_item));
      if (peer->supports_compressed_blocks())
      {
        // the peer can handle some form of compressed data.
        if (peer->requires_alternate_compression_for_block(full_block))
        {
          //fc_ilog(fc::logger::get("default"), "sending ALTERNATE compressed block");
          return message(full_block->get_alternate_compressed_block());
        }
        else
          return message(full_block->get_compressed_block());
      }
      else
        return block_message(full_block);
    }

    void peer_connection::virtual_queued_block_message::prepare(peer_connection_delegate* node, peer_connection* peer)
    {
      if (looked_up)
        return;
      looked_up = true;
      try
      {
        full_block = node->get_block_to_send(peer, requested_item);
      }
      catch (const fc::canceled_exception&)
      {
        throw;
      }
      catch (const fc::exception& e)
      {
        // the peer is told we don't have the block, rather than the send queue stopping at this message
        wlog("Unable to look up block ${id} requested by peer ${peer}: ${e}",
             ("id", requested_item)("peer", peer->get_remote_endpoint())("e", e.to_string()));
      }
      catch (const std::exception& e)
      {
        wlog("Unable to look up block ${id} requested by peer ${peer}: ${e}",
             ("id", requested_item)("peer", peer->get_remote_endpoint())("e", e.what()));
      }
    }

    size_t peer_connection::virtual_queued_block_message::get_size_in_queue()
    {
      // the object itself is the queue's per-message overhead
      return sizeof(requested_item);
    }

    size_t peer_connection::counted_size_in_queue(queued_message& queued)
    {
      // a queued message's own object, a heap block header and its slot in the queue
      constexpr size_t outside_the_object = sizeof(std::unique_ptr<queued_message>) + 2 * sizeof(void*);
      static_assert(sizeof(real_queued_message) + outside_the_object <= GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES, "the overhead must cover a queued message");
      static_assert(sizeof(queued_transaction_message) + outside_the_object <= GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES, "the overhead must cover a queued message");
      static_assert(sizeof(virtual_queued_block_message) + outside_the_object <= GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES, "the overhead must cover a queued message");
      return GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES + queued.get_size_in_queue();
    }

    peer_connection::peer_connection(peer_connection_delegate* delegate) :
      _node(delegate),
      _message_connection(this),
      direction(peer_connection_direction::unknown),
      is_firewalled(firewalled_state::unknown),
      our_state(our_connection_state::disconnected),
      they_have_requested_close(false),
      their_state(their_connection_state::disconnected),
      we_have_requested_close(false),
      negotiation_status(connection_negotiation_status::disconnected),
      peer_needs_sync_items_from_us(true),
      we_need_sync_items_from_peer(true),
      inhibit_fetching_sync_blocks(false),
      transaction_fetching_inhibited_until(fc::time_point::min()),
      firewall_check_state(nullptr),
#ifndef NDEBUG
      _thread(&fc::thread::current()),
#endif
      _currently_handling_message(false)
    {
    }

    peer_connection_ptr peer_connection::make_shared(peer_connection_delegate* delegate)
    {
      // The lifetime of peer_connection objects is managed by shared_ptrs in node.  The peer_connection
      // is responsible for notifying the node when it should be deleted, and the process of deleting it
      // cleans up the peer connection's asynchronous tasks which are responsible for notifying the node
      // when it should be deleted.
      // To ease this vicious cycle, we slightly delay the execution of the destructor until the
      // current task yields.  In the (not uncommon) case where it is the task executing
      // connect_to or read_loop, this allows the task to finish before the destructor is forced
      // to cancel it.
      return peer_connection_ptr(new peer_connection(delegate));
      //, [](peer_connection* peer_to_delete){ fc::async([peer_to_delete](){delete peer_to_delete;}); });
    }

    void peer_connection::destroy(const char* caller)
    {
      VERIFY_CORRECT_THREAD();

#if 0 // this gets too verbose
#ifndef NDEBUG
      struct scope_logger {
        fc::optional<fc::ip::endpoint> endpoint;
        scope_logger(const fc::optional<fc::ip::endpoint>& endpoint) : endpoint(endpoint) { dlog("entering peer_connection::destroy() for peer ${endpoint}", ("endpoint", endpoint)); }
        ~scope_logger() { dlog("leaving peer_connection::destroy() for peer ${endpoint}", ("endpoint", endpoint)); }
      } send_message_scope_logger(get_remote_endpoint());
#endif
#endif

      try
      {
        dlog("calling close_connection()");
        close_connection();
        dlog("close_connection completed normally");
      }
      catch ( const fc::canceled_exception& )
      {
        assert(false && "the task that deletes peers should not be canceled because it will prevent us from cleaning up correctly");
      }
      catch ( ... )
      {
        dlog("close_connection threw");
      }

      try
      {
        dlog("canceling _send_queued_messages task");
        _send_queued_messages_done.cancel_and_wait(__FUNCTION__);
        dlog("cancel_and_wait completed normally");
      }
      catch( const fc::exception& e )
      {
        wlog("Unexpected exception from peer_connection's send_queued_messages_task : ${e}", ("e", e));
      }
      catch( ... )
      {
        wlog("Unexpected exception from peer_connection's send_queued_messages_task");
      }

      try
      {
        dlog("canceling accept_or_connect_task");
        accept_or_connect_task_done.cancel_and_wait(__FUNCTION__);
        dlog("accept_or_connect_task completed normally");
      }
      catch( const fc::exception& e )
      {
        wlog("Unexpected exception from peer_connection's accept_or_connect_task : ${e}", ("e", e));
      }
      catch( ... )
      {
        wlog("Unexpected exception from peer_connection's accept_or_connect_task");
      }

      _message_connection.destroy_connection(caller); // shut down the read loop
    }

    peer_connection::~peer_connection()
    {
      VERIFY_CORRECT_THREAD();
      destroy(__FUNCTION__);
      delete std::exchange(firewall_check_state, nullptr);
    }

    fc::tcp_socket& peer_connection::get_socket()
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_socket();
    }

    void peer_connection::accept_connection()
    {
      VERIFY_CORRECT_THREAD();

      struct scope_logger {
        scope_logger() { dlog("entering peer_connection::accept_connection()"); }
        ~scope_logger() { dlog("leaving peer_connection::accept_connection()"); }
      } accept_connection_scope_logger;

      try
      {
        assert( our_state == our_connection_state::disconnected &&
                their_state == their_connection_state::disconnected );
        direction = peer_connection_direction::inbound;
        negotiation_status = connection_negotiation_status::accepting;
        _message_connection.accept();           // perform key exchange
        negotiation_status = connection_negotiation_status::accepted;
        _remote_endpoint = _message_connection.get_socket().remote_endpoint();

        // firewall-detecting info is pretty useless for inbound connections, but initialize
        // it the best we can
        fc::ip::endpoint local_endpoint = _message_connection.get_socket().local_endpoint();
        _local_endpoint = local_endpoint;
        inbound_address = local_endpoint.get_address();
        inbound_port = local_endpoint.port();
        outbound_port = inbound_port;

        their_state = their_connection_state::just_connected;
        our_state = our_connection_state::just_connected;
        ilog( "established inbound connection from ${remote_endpoint}, sending hello", ("remote_endpoint", _message_connection.get_socket().remote_endpoint() ) );
      }
      catch ( const fc::exception& e )
      {
        wlog( "error accepting connection ${e}", ("e", e.to_detail_string() ) );
        throw;
      }
    }

    void peer_connection::connect_to( const fc::ip::endpoint& remote_endpoint, fc::optional<fc::ip::endpoint> local_endpoint )
    {
      VERIFY_CORRECT_THREAD();
      try
      {
        assert( our_state == our_connection_state::disconnected &&
                their_state == their_connection_state::disconnected );
        direction = peer_connection_direction::outbound;

        _remote_endpoint = remote_endpoint;
        if( local_endpoint )
        {
          // the caller wants us to bind the local side of this socket to a specific ip/port
          // This depends on the ip/port being unused, and on being able to set the
          // SO_REUSEADDR/SO_REUSEPORT flags, and either of these might fail, so we need to
          // detect if this fails.
          try
          {
            _message_connection.bind( *local_endpoint );
          }
          catch ( const fc::canceled_exception& )
          {
            throw;
          }
          catch ( const fc::exception& except )
          {
            wlog( "Failed to bind to desired local endpoint ${endpoint}, will connect using an OS-selected endpoint: ${except}", ("endpoint", *local_endpoint )("except", except ) );
          }
        }
        negotiation_status = connection_negotiation_status::connecting;
        _message_connection.connect_to( remote_endpoint );
        _local_endpoint = _message_connection.get_socket().local_endpoint();
        negotiation_status = connection_negotiation_status::connected;
        their_state = their_connection_state::just_connected;
        our_state = our_connection_state::just_connected;
        ilog( "established outbound connection to ${remote_endpoint}", ("remote_endpoint", remote_endpoint ) );
      }
      catch ( fc::exception& e )
      {
        elog( "fatal: error connecting to peer ${remote_endpoint}: ${e}", ("remote_endpoint", remote_endpoint )("e", e.to_detail_string() ) );
        throw;
      }
    } // connect_to()

    void peer_connection::on_message( message_oriented_connection* originating_connection, const message& received_message )
    {
      VERIFY_CORRECT_THREAD();
      _currently_handling_message = true;
      BOOST_SCOPE_EXIT(this_) {
        this_->_currently_handling_message = false;
      } BOOST_SCOPE_EXIT_END
      _node->on_message( this, received_message );
    }

    void peer_connection::on_connection_closed( message_oriented_connection* originating_connection )
    {
      VERIFY_CORRECT_THREAD();
      negotiation_status = connection_negotiation_status::closed;
      _node->on_connection_closed( this );
    }

    void peer_connection::send_queued_messages_task()
    {
      VERIFY_CORRECT_THREAD();
#ifndef NDEBUG
      struct counter {
        unsigned& _send_message_queue_tasks_counter;
        counter(unsigned& var) : _send_message_queue_tasks_counter(var) { /* dlog("entering peer_connection::send_queued_messages_task()"); */ assert(_send_message_queue_tasks_counter == 0); ++_send_message_queue_tasks_counter; }
        ~counter() { assert(_send_message_queue_tasks_counter == 1); --_send_message_queue_tasks_counter; /* dlog("leaving peer_connection::send_queued_messages_task()"); */ }
      } concurrent_invocation_counter(_send_message_queue_tasks_running);
#endif
      while (!_queued_messages.empty() || queue_deferred_transaction_replies() || queue_deferred_transaction_inventory())
      {
        // the previous batch gave its queue space back, which may make room for replies and inventory waiting for it
        queue_deferred_transaction_replies();
        queue_deferred_transaction_inventory();
        wait_for_transaction_batch_to_grow();
        // the loop runs while anything is queued, but the body takes nothing from an empty queue however it got here
        if (_queued_messages.empty())
          continue;

        // start the lookups (and the worker-thread compression) of the next few queued blocks before their turn;
        // only this task removes messages from the queue, so the ones prepared here are still queued or in the batch
        for (size_t i = 0; i < _queued_messages.size() && i < GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD; ++i)
          _queued_messages[i]->prepare(_node, this);

        // take everything queued, up to the batch bound, so it goes out in one socket write;
        // get_message_to_write() is still called here, at send time, because block messages are built lazily
        std::vector<std::unique_ptr<queued_message>> batch;
        std::vector<message_to_write> messages_to_send;
        // messages built at send time; the queued ones in `batch` and the shared transactions are written in place
        std::deque<message> built_messages;
        // every popped message, sent or dropped, leaves the queue's size exactly once, however this batch ends
        BOOST_SCOPE_EXIT(this_, &batch) {
          for (const std::unique_ptr<queued_message>& popped_message : batch)
          {
            this_->_total_queued_messages_size -= counted_size_in_queue(*popped_message);
            if (popped_message->outside_queue_limit)
              this_->_queued_outside_limit_size = 0;
          }
        } BOOST_SCOPE_EXIT_END
        size_t batch_size = 0;
        do
        {
          batch.emplace_back(std::move(_queued_messages.front()));
          _queued_messages.pop_front();
          if (_queued_block_traffic_end > 0)
            --_queued_block_traffic_end;
          if (!batch.back()->may_wait_for_batch)
            --_queued_messages_not_waiting_for_batch;
          batch.back()->transmission_start_time = fc::time_point::now();
          if (!build_queued_message(*batch.back(), batch.size() - 1, messages_to_send, built_messages))
            break; // send what was built before it; the rest of the queue goes in the next batch
          batch_size += sizeof(message_header) + messages_to_send.back().header.size;
        } while (!_queued_messages.empty() && batch_size < GRAPHENE_NET_MAXIMUM_BATCHED_SEND_BYTES);
        try
        {
          _write_in_progress = true;
          BOOST_SCOPE_EXIT(this_) { this_->_write_in_progress = false; } BOOST_SCOPE_EXIT_END
          // the messages up to the last block request go out in a write of their own, so a block request counts as
          // written when its own bytes are, not when a peer that reads slowly took the rest of the batch.  A message
          // that wasn't built (the batch ended before it) is the last one, and isn't sent
          size_t block_requests_end = 0;
          for (size_t i = 0; i < messages_to_send.size(); ++i)
            if (batch[i]->is_block_request)
              block_requests_end = i + 1;
          if (block_requests_end != 0 && block_requests_end < messages_to_send.size())
          {
            _message_connection.send_messages(std::vector<message_to_write>(messages_to_send.begin(), messages_to_send.begin() + block_requests_end));
            record_block_requests_written(batch, block_requests_end);
            _message_connection.send_messages(std::vector<message_to_write>(messages_to_send.begin() + block_requests_end, messages_to_send.end()));
          }
          else
          {
            _message_connection.send_messages(messages_to_send);
            record_block_requests_written(batch, block_requests_end);
          }
          if (!messages_to_send.empty())
            _node->on_messages_written(messages_to_send.size(), batch_size);
        }
        catch (const fc::canceled_exception&)
        {
          dlog("message_oriented_connection::send_messages() was canceled, rethrowing canceled_exception");
          throw;
        }
        catch (const fc::exception& send_error)
        {
          elog("Error sending message: ${exception}.  Closing connection.", ("exception", send_error));
          try
          {
            close_connection();
          }
          catch (const fc::exception& close_error)
          {
            elog("Caught error while closing connection: ${exception}", ("exception", close_error));
          }
          return;
        }
        catch (const std::exception& e)
        {
          elog("message_oriented_exception::send_messages() threw a std::exception(): ${what}", ("what", e.what()));
        }
        catch (...)
        {
          elog("message_oriented_exception::send_messages() threw an unhandled exception");
        }
        const fc::time_point transmission_finish_time = fc::time_point::now();
        for (const std::unique_ptr<queued_message>& sent_message : batch)
          sent_message->transmission_finish_time = transmission_finish_time;
      }
      //dlog("leaving peer_connection::send_queued_messages_task() due to queue exhaustion");
    }

    void peer_connection::record_block_requests_written(const std::vector<std::unique_ptr<queued_message>>& batch, size_t written_count)
    {
      const fc::time_point written = fc::time_point::now();
      for (size_t i = 0; i < written_count; ++i)
        if (batch[i]->is_block_request)
          items_requested_from_peer.record_block_requests_written(batch[i]->enqueue_time, written);
    }

    bool peer_connection::build_queued_message(queued_message& message_to_build, size_t queue_position,
                                               std::vector<message_to_write>& messages_to_write, std::deque<message>& built_messages)
    {
      // a message that cannot be built (a block whose compression fails) is dropped on its own, so the
      // peer still gets everything else; if it asked for this item, it asks again or times out the request
      try
      {
        messages_to_write.emplace_back(message_to_build.get_message_to_write(_node, this, built_messages));
        return true;
      }
      catch (const fc::canceled_exception&)
      {
        throw;
      }
      catch (const fc::exception& e)
      {
        elog("Dropping queued ${type} at queue position ${position}, building it failed: ${e}",
             ("type", boost::core::demangle(typeid(message_to_build).name()))("position", queue_position)("e", e.to_detail_string()));
      }
      catch (const std::exception& e)
      {
        elog("Dropping queued ${type} at queue position ${position}, building it threw a std::exception: ${what}",
             ("type", boost::core::demangle(typeid(message_to_build).name()))("position", queue_position)("what", e.what()));
      }
      catch (...)
      {
        elog("Dropping queued ${type} at queue position ${position}, building it threw an unhandled exception",
             ("type", boost::core::demangle(typeid(message_to_build).name()))("position", queue_position));
      }
      return false;
    }

    bool peer_connection::send_flush_wait_is_over() const
    {
      return _queued_messages_not_waiting_for_batch > 0 ||
             _total_queued_messages_size >= GRAPHENE_NET_MAXIMUM_BATCHED_SEND_BYTES;
    }

    void peer_connection::wait_for_transaction_batch_to_grow()
    {
      if (_queued_messages.empty() || _send_flush_delay.count() <= 0 || send_flush_wait_is_over())
        return;
      const fc::time_point flush_deadline = _queued_messages.front()->enqueue_time + _send_flush_delay;
      if (flush_deadline <= fc::time_point::now())
        return;

      // a local reference keeps the promise alive while send_queueable_message() fulfills and drops the member;
      // the wait does not hold the connection's send guard, and canceling this task ends it like any fc wait
      fc::promise<void>::ptr delay_ended = fc::promise<void>::create("graphene::net::peer_connection::send_flush_delay_ended");
      _send_flush_delay_ended = delay_ended;
      BOOST_SCOPE_EXIT(this_) { this_->_send_flush_delay_ended.reset(); } BOOST_SCOPE_EXIT_END
      try
      {
        delay_ended->wait_until(flush_deadline);
      }
      catch (const fc::timeout_exception&) //intentionally not logged, the delay elapsed
      {
      }
    }

    bool peer_connection::send_queueable_message(std::unique_ptr<queued_message>&& message_to_send)
    {
      VERIFY_CORRECT_THREAD();
      // once the queue has reached its limit the connection is closed, so nothing queued after that would ever
      // be sent: it isn't queued at all, however much the peer's last request asked for
      if (_send_queue_limit_exceeded)
        return false;
      const size_t message_size = counted_size_in_queue(*message_to_send);
      // a transaction may be as large as the head block allows (maximum_block_size - 256), which may be more than the
      // limit, so one message at a time is queued outside it, whatever its size and whatever is queued with it: one
      // larger than the limit, or one its queuer asks that place for.  The rest of the queue is held to the limit
      // without it, so the block traffic and control messages queued with it don't close the connection, and a
      // second such message while one is queued or being written does
      const bool outside_queue_limit = _queued_outside_limit_size == 0 &&
        (message_size > GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES || message_to_send->outside_queue_limit);
      message_to_send->outside_queue_limit = outside_queue_limit;
      if (outside_queue_limit)
        _queued_outside_limit_size = message_size;
      else if (_total_queued_messages_size - _queued_outside_limit_size + message_size > GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES)
      {
        _send_queue_limit_exceeded = true;
        elog("send queue exceeded maximum size of ${max} bytes (current size ${current} bytes, ${outside} of them one message outside the limit)",
             ("max", GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES)("current", _total_queued_messages_size + message_size)
             ("outside", _queued_outside_limit_size));
        try
        {
          close_connection();
        }
        catch (const fc::exception& e)
        {
          elog("Caught error while closing connection: ${exception}", ("exception", e));
        }
        return false;
      }
      if (_queued_messages.empty() && !_write_in_progress)
        _send_pending_since = fc::time_point::now();
      _total_queued_messages_size += message_size;
      if (!message_to_send->may_wait_for_batch)
        ++_queued_messages_not_waiting_for_batch;
      if (message_to_send->is_block_traffic)
      {
        // behind the block traffic queued before it, ahead of the first transaction traffic queued after that; the
        // messages that are neither keep their place, so it passes one of them only where that one waits behind transactions
        const auto first_transaction_behind_blocks =
          std::find_if(_queued_messages.begin() + _queued_block_traffic_end, _queued_messages.end(),
                       [](const std::unique_ptr<queued_message>& queued) { return queued->may_wait_for_batch; });
        const auto queued_block_traffic = _queued_messages.insert(first_transaction_behind_blocks, std::move(message_to_send));
        _queued_block_traffic_end = queued_block_traffic - _queued_messages.begin() + 1;
      }
      else
        _queued_messages.emplace_back(std::move(message_to_send));

      if( _send_queued_messages_done.valid() && _send_queued_messages_done.canceled() )
        FC_THROW_EXCEPTION(fc::exception, "Attempting to send a message on a connection that is being shut down");

      if (_send_flush_delay_ended && send_flush_wait_is_over())
      {
        _send_flush_delay_ended->set_value();
        _send_flush_delay_ended.reset();
      }

      if (!_send_queued_messages_done.valid() || _send_queued_messages_done.ready())
      {
        //dlog("peer_connection::send_message() is firing up send_queued_message_task");
        _send_queued_messages_done = fc::async([this](){ send_queued_messages_task(); }, "send_queued_messages_task");
      }
      //else
      //  dlog("peer_connection::send_message() doesn't need to fire up send_queued_message_task, it's already running");
      return true;
    }

    void peer_connection::send_message(const message& message_to_send, size_t message_send_time_field_offset)
    {
      VERIFY_CORRECT_THREAD();
      //dlog("peer_connection::send_message() enqueueing message of type ${type} for peer ${endpoint}",
      //     ("type", message_to_send.msg_type)("endpoint", get_remote_endpoint()));
      if (is_transaction_inventory(message_to_send))
      {
        send_transaction_inventory(message_to_send.as<item_ids_inventory_message>().item_hashes_available);
        return;
      }
      std::unique_ptr<queued_message> message_to_enqueue(new real_queued_message(message_to_send, message_send_time_field_offset));
      message_to_enqueue->may_wait_for_batch = is_transaction_traffic(message_to_send);
      message_to_enqueue->is_block_traffic = is_block_traffic(message_to_send);
      message_to_enqueue->is_block_request = message_to_send.msg_type == fetch_items_message_type &&
                                             lists_items_of_type(message_to_send, block_message_type);
      send_queueable_message(std::move(message_to_enqueue));
    }

    void peer_connection::send_transaction_inventory(const std::vector<item_hash_t>& ids)
    {
      VERIFY_CORRECT_THREAD();
      defer_transaction_inventory(_deferred_transaction_inventory, ids);
    }

    void peer_connection::send_fast_confirm_inventory(const std::vector<item_hash_t>& ids)
    {
      VERIFY_CORRECT_THREAD();
      defer_transaction_inventory(_deferred_fast_confirm_inventory, ids);
    }

    void peer_connection::defer_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, const std::vector<item_hash_t>& ids)
    {
      // an inventory only tells the peer what it may ask for, so a burst of them toward a peer reading slower than
      // they come waits for the queue rather than closing the connection, and is thinned out only past a bound
      if (_send_queue_limit_exceeded || ids.empty())
        return;
      waiting.push_back(deferred_transaction_inventory{fc::time_point::now(), ids});
      _deferred_transaction_inventory_ids += ids.size();
      queue_deferred_transaction_inventory();
      if (_deferred_transaction_inventory_ids > GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER)
      {
        const size_t excess = _deferred_transaction_inventory_ids - GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER;
        _transaction_inventory_ids_dropped_since_report += excess;
        _deferred_transaction_inventory_ids -= excess;
        drop_oldest_transaction_inventory(_deferred_fast_confirm_inventory,
                                          drop_oldest_transaction_inventory(_deferred_transaction_inventory, excess));
        report_dropped_transaction_inventory();
      }
    }

    size_t peer_connection::drop_oldest_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, size_t count)
    {
      while (count > 0 && !waiting.empty())
      {
        std::vector<item_hash_t>& oldest = waiting.front().ids;
        if (oldest.size() > count)
        {
          oldest.erase(oldest.begin(), oldest.begin() + count);
          return 0;
        }
        count -= oldest.size();
        waiting.pop_front();
      }
      return count;
    }

    void peer_connection::set_send_flush_delay(fc::microseconds delay)
    {
      VERIFY_CORRECT_THREAD();
      _send_flush_delay = delay;
    }

    void peer_connection::send_block_message(const item_hash_t& requested_item)
    {
      VERIFY_CORRECT_THREAD();
      send_queueable_message(std::make_unique<virtual_queued_block_message>(requested_item));
    }

    void peer_connection::send_transaction_message(const std::shared_ptr<full_transaction_type>& full_transaction)
    {
      VERIFY_CORRECT_THREAD();
      send_queueable_message(std::make_unique<queued_transaction_message>(full_transaction));
    }

    bool peer_connection::send_transaction_reply(const std::shared_ptr<full_transaction_type>& full_transaction)
    {
      VERIFY_CORRECT_THREAD();
      const size_t transaction_size = full_transaction->get_transaction_size();
      if (_deferred_transaction_replies.size() >= GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER ||
          _deferred_transaction_reply_bytes + transaction_size > GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER)
        return false;
      _deferred_transaction_replies.push_back(full_transaction);
      _deferred_transaction_reply_bytes += transaction_size;
      queue_deferred_transaction_replies();
      return true;
    }

    fc::time_point peer_connection::get_send_progress_time() const
    {
      VERIFY_CORRECT_THREAD();
      if (_queued_messages.empty() && !_write_in_progress)
        return fc::time_point::maximum();
      return std::max(_send_pending_since, _message_connection.get_last_write_progress_time());
    }

    bool peer_connection::queue_deferred_transaction_replies()
    {
      // replies are queued in the order asked for.  One that fits the budget beside what is queued (not counting the
      // message outside the queue's limit, so the replies behind a large one aren't held up by it) is queued.  One
      // larger than the budget, as a transaction may be as large as the head block allows (maximum_block_size - 256),
      // takes the queue's one place outside its limit once that is free: it waits for at most the large message
      // before it, not for the queue to empty.  While any wait the queue holds something, so the send task runs, and
      // transaction inventory other than fast-confirms' isn't queued, so the transaction traffic ahead of them drains
      bool queued_any = false;
      while (!_deferred_transaction_replies.empty() && !_send_queue_limit_exceeded)
      {
        const size_t reply_size = _deferred_transaction_replies.front()->get_transaction_size();
        const size_t reply_size_in_queue = GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES + reply_size;
        const bool larger_than_budget = reply_size_in_queue > GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES;
        if (larger_than_budget ? _queued_outside_limit_size != 0
                               : _total_queued_messages_size - _queued_outside_limit_size + reply_size_in_queue >
                                   GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES)
          break;
        std::unique_ptr<queued_message> reply = std::make_unique<queued_transaction_message>(_deferred_transaction_replies.front());
        _deferred_transaction_replies.pop_front();
        _deferred_transaction_reply_bytes -= reply_size;
        reply->outside_queue_limit = larger_than_budget;
        if (!send_queueable_message(std::move(reply)))
          break;
        queued_any = true;
      }
      return queued_any;
    }

    bool peer_connection::queue_deferred_transaction_inventory()
    {
      const fc::time_point oldest_to_keep = fc::time_point::now() - fc::milliseconds(GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS);
      drop_stale_transaction_inventory(_deferred_fast_confirm_inventory, oldest_to_keep);
      drop_stale_transaction_inventory(_deferred_transaction_inventory, oldest_to_keep);
      // a fast-confirm helps its block become irreversible only while it is new, so it doesn't wait for the replies
      // to drain, which may take the time it is worth: a peer that keeps the waiting replies at their bound would
      // otherwise hear of none.  The rest waits for them
      bool queued_any = queue_waiting_transaction_inventory(_deferred_fast_confirm_inventory, true);
      if (_deferred_transaction_replies.empty())
        queued_any = queue_waiting_transaction_inventory(_deferred_transaction_inventory, false) || queued_any;
      // the count left from the last burst that dropped some is logged once the ones that waited are on their way
      if (_deferred_transaction_inventory.empty() && _deferred_fast_confirm_inventory.empty())
        report_dropped_transaction_inventory();
      return queued_any;
    }

    bool peer_connection::queue_waiting_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, bool fast_confirms)
    {
      const size_t budget = fast_confirms ? GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES
                                          : GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES;
      bool queued_any = false;
      while (!waiting.empty() && !_send_queue_limit_exceeded)
      {
        // the message outside the queue's limit counts for the other inventory, which waits while one is queued or
        // being written; fast-confirms are queued ahead of one that is queued
        const size_t queued = fast_confirms ? _total_queued_messages_size - _queued_outside_limit_size : _total_queued_messages_size;
        if (queued >= budget)
          break;
        // as many as the room left in the budget takes, so the next ids don't wait for room for a whole message
        const size_t count = inventory_ids_fitting(budget - queued,
                                                   std::min<size_t>(_deferred_transaction_inventory_ids, GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_IDS_PER_MESSAGE));
        if (count == 0)
          break;
        // the newest batch first: a burst that waits for the queue to drain doesn't hold up the batches after it,
        // as each batch drains before any older one.  Within a batch the ids keep their order, so a transaction is
        // advertised after those it depends on
        std::vector<item_hash_t> ids;
        ids.reserve(count);
        while (ids.size() < count && !waiting.empty())
        {
          std::vector<item_hash_t>& newest = waiting.back().ids;
          const size_t taken = std::min(count - ids.size(), newest.size());
          for (auto id = newest.begin(); id != newest.begin() + taken; ++id)
            if (_node->is_transaction_to_advertise(*id))
              ids.push_back(*id);
            else
              ++_stale_transaction_inventory_ids_since_report;
          newest.erase(newest.begin(), newest.begin() + taken);
          _deferred_transaction_inventory_ids -= taken;
          if (newest.empty())
            waiting.pop_back();
        }
        if (ids.empty())
          continue;
        std::unique_ptr<queued_message> inventory(new real_queued_message(message(item_ids_inventory_message(trx_message_type, ids))));
        inventory->may_wait_for_batch = !fast_confirms;
        inventory->is_block_traffic = fast_confirms;
        if (!send_queueable_message(std::move(inventory)))
          break;
        queued_any = true;
      }
      return queued_any;
    }

    void peer_connection::drop_stale_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, fc::time_point oldest_to_keep)
    {
      while (!waiting.empty() && waiting.front().deferred_at < oldest_to_keep)
      {
        const size_t stale = waiting.front().ids.size();
        _stale_transaction_inventory_ids_since_report += stale;
        _deferred_transaction_inventory_ids -= stale;
        waiting.pop_front();
      }
    }

    void peer_connection::report_dropped_transaction_inventory()
    {
      if (_transaction_inventory_ids_dropped_since_report == 0 && _stale_transaction_inventory_ids_since_report == 0)
        return;
      const fc::time_point now = fc::time_point::now();
      if (now - _last_dropped_transaction_inventory_report_time < fc::seconds(GRAPHENE_NET_DROPPED_TRANSACTION_INVENTORY_REPORT_INTERVAL_SEC))
        return;
      wlog("dropped ${count} transaction id(s) to advertise to peer ${peer} since the last report: ${over} because more than "
           "${max} waited for its send queue, which holds ${queued} bytes, to drain below the ${budget} bytes transaction "
           "inventory may take, and ${stale} that waited over ${age} ms or whose transaction is no longer cached",
           ("count", _transaction_inventory_ids_dropped_since_report + _stale_transaction_inventory_ids_since_report)
           ("peer", get_remote_endpoint())("over", _transaction_inventory_ids_dropped_since_report)
           ("max", GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER)("queued", _total_queued_messages_size)
           ("budget", GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES)
           ("stale", _stale_transaction_inventory_ids_since_report)("age", GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS));
      _transaction_inventory_ids_dropped_since_report = 0;
      _stale_transaction_inventory_ids_since_report = 0;
      _last_dropped_transaction_inventory_report_time = now;
    }

    void peer_connection::close_connection()
    {
      VERIFY_CORRECT_THREAD();
      negotiation_status = connection_negotiation_status::closing;
      if (connection_terminated_time == fc::time_point::min())
        connection_terminated_time = fc::time_point::now();
      _message_connection.close_connection();
    }

    size_t peer_connection::take_addresses(size_t offered, fc::time_point now)
    {
      if (now - _address_window_start >= fc::minutes(1))
      {
        _address_window_start = now;
        _addresses_taken_in_window = 0;
      }
      const size_t taken = std::min({offered, size_t(GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE),
                                     size_t(GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE) - _addresses_taken_in_window});
      _addresses_taken_in_window += taken;
      return taken;
    }

    void peer_connection::record_connection_closed_error(const fc::exception& reason, bool is_failure)
    {
      VERIFY_CORRECT_THREAD();
      if (!connection_closed_error)
      {
        connection_closed_error = bounded_peer_error(reason);
        connection_closed_by_failure = is_failure;
      }
    }

    fc::exception peer_connection::get_connection_closed_reason() const
    {
      if (connection_closed_error)
        return *connection_closed_error;
      return fc::exception(FC_LOG_MESSAGE(info, "lost connection to peer"));
    }

    void peer_connection::record_connection_closed_in(potential_peer_record& record) const
    {
      record.last_error = get_connection_closed_reason();
      if (connection_closed_by_failure)
        record.last_failed_time = fc::time_point::now();
    }

    void peer_connection::destroy_connection(const char* caller)
    {
      VERIFY_CORRECT_THREAD();
      negotiation_status = connection_negotiation_status::closing;
      destroy(caller);
    }

    void peer_connection::allow_full_size_messages()
    {
      VERIFY_CORRECT_THREAD();
      _message_connection.allow_full_size_messages();
    }

    uint64_t peer_connection::get_total_bytes_sent() const
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_total_bytes_sent();
    }

    uint64_t peer_connection::get_total_bytes_received() const
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_total_bytes_received();
    }

    fc::time_point peer_connection::get_last_message_sent_time() const
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_last_message_sent_time();
    }

    fc::time_point peer_connection::get_last_message_received_time() const
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_last_message_received_time();
    }

    const message_in_progress* peer_connection::get_block_message_in_progress() const
    {
      VERIFY_CORRECT_THREAD();
      const std::optional<message_in_progress>& in_progress = _message_connection.get_message_in_progress();
      if (in_progress && (in_progress->msg_type == block_message_type || in_progress->msg_type == compressed_block_message_type))
        return &*in_progress;
      return nullptr;
    }

    fc::optional<fc::ip::endpoint> peer_connection::get_remote_endpoint() const
    {
      VERIFY_CORRECT_THREAD();
      return _remote_endpoint;
    }
    fc::optional<fc::ip::endpoint> peer_connection::get_local_endpoint() const
    {
      VERIFY_CORRECT_THREAD();
      return _local_endpoint;
    }

    void peer_connection::set_remote_endpoint( fc::optional<fc::ip::endpoint> new_remote_endpoint )
    {
      VERIFY_CORRECT_THREAD();
      _remote_endpoint = new_remote_endpoint;
    }

    bool peer_connection::busy() const
    {
      VERIFY_CORRECT_THREAD();
      return !items_requested_from_peer.empty() || !sync_items_requested_from_peer.empty() || item_ids_requested_from_peer;
    }

    bool peer_connection::idle() const
    {
      VERIFY_CORRECT_THREAD();
      return !busy();
    }

    bool peer_connection::idle_block_source(fc::time_point now) const
    {
      VERIFY_CORRECT_THREAD();
      return idle() && now - last_transaction_advertisement_time < fc::minutes(GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES);
    }

    bool peer_connection::can_take_item_request() const
    {
      VERIFY_CORRECT_THREAD();
      return items_requested_from_peer.blocks() == 0 && sync_items_requested_from_peer.empty() && !item_ids_requested_from_peer;
    }

    bool peer_connection::is_currently_handling_message() const
    {
      VERIFY_CORRECT_THREAD();
      return _currently_handling_message;
    }

    bool peer_connection::is_transaction_fetching_inhibited() const
    {
      VERIFY_CORRECT_THREAD();
      return transaction_replies_backlogged || transaction_fetching_inhibited_until > fc::time_point::now();
    }

    bool peer_connection::is_block_fetching_deprioritized() const
    {
      VERIFY_CORRECT_THREAD();
      return block_fetching_deprioritized_until > fc::time_point::now();
    }

    void peer_connection::deprioritize_block_fetching()
    {
      VERIFY_CORRECT_THREAD();
      block_fetching_deprioritized_until = fc::time_point::now() + fc::seconds(GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC);
    }

    void peer_connection::restore_block_fetching_priority()
    {
      VERIFY_CORRECT_THREAD();
      block_fetching_deprioritized_until = fc::time_point();
    }

    fc::sha512 peer_connection::get_shared_secret() const
    {
      VERIFY_CORRECT_THREAD();
      return _message_connection.get_shared_secret();
    }

    void peer_connection::clear_old_inventory()
    {
      VERIFY_CORRECT_THREAD();
      fc::time_point_sec oldest_inventory_to_keep(fc::time_point::now() - fc::minutes(GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES));

      // expire old items from block_inventory_advertised_to_peer
      auto oldest_inventory_to_keep_iter = block_inventory_advertised_to_peer.get<timestamp_index>().lower_bound(oldest_inventory_to_keep);
      auto begin_iter = block_inventory_advertised_to_peer.get<timestamp_index>().begin();
      unsigned number_of_elements_advertised_to_peer_to_discard = std::distance(begin_iter, oldest_inventory_to_keep_iter);
      block_inventory_advertised_to_peer.get<timestamp_index>().erase(begin_iter, oldest_inventory_to_keep_iter);

      // also expire items from block_inventory_peer_advertised_to_us
      oldest_inventory_to_keep_iter = block_inventory_peer_advertised_to_us.get<timestamp_index>().lower_bound(oldest_inventory_to_keep);
      begin_iter = block_inventory_peer_advertised_to_us.get<timestamp_index>().begin();
      unsigned number_of_elements_peer_advertised_to_discard = std::distance(begin_iter, oldest_inventory_to_keep_iter);
      block_inventory_peer_advertised_to_us.get<timestamp_index>().erase(begin_iter, oldest_inventory_to_keep_iter);

      // deferred advertisements this old have most likely fallen out of the peer's cache, so we couldn't fetch them anyway
      oldest_inventory_to_keep_iter = transaction_inventory_deferred.get<timestamp_index>().lower_bound(oldest_inventory_to_keep);
      begin_iter = transaction_inventory_deferred.get<timestamp_index>().begin();
      inventory_advertisements_dropped_since_report += std::distance(begin_iter, oldest_inventory_to_keep_iter);
      transaction_inventory_deferred.get<timestamp_index>().erase(begin_iter, oldest_inventory_to_keep_iter);
      if (number_of_elements_advertised_to_peer_to_discard > 0 || number_of_elements_peer_advertised_to_discard > 0)
        dlog("Expiring old block inventory for peer ${peer}: removing ${to_peer} blocks advertised to peer (${remain_to_peer} left), and ${to_us} advertised to us (${remain_to_us} left)",
             ("peer", get_remote_endpoint())
             ("to_peer", number_of_elements_advertised_to_peer_to_discard)("remain_to_peer", block_inventory_advertised_to_peer.size())
             ("to_us", number_of_elements_peer_advertised_to_discard)("remain_to_us", block_inventory_peer_advertised_to_us.size()));
    }

    // remember a transaction advertisement we can't record yet because the inventory is full;
    // when the deferred list is full as well, the advertisement is dropped
    void peer_connection::defer_transaction_advertisement(const item_id& item)
    {
      VERIFY_CORRECT_THREAD();
      if (transaction_inventory_deferred.size() >= GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * GRAPHENE_NET_MAX_TRX_PER_SECOND * 60)
      {
        ++inventory_advertisements_dropped_since_report;
        return;
      }
      if (transaction_inventory_deferred.insert(timestamped_item_id(item, fc::time_point::now())).second)
        ++inventory_advertisements_deferred_since_report;
    }

    bool peer_connection::performing_firewall_check() const
    {
      return firewall_check_state && firewall_check_state->kind == firewall_check_state_data::kind_t::test_dial;
    }

    fc::optional<fc::ip::endpoint> peer_connection::get_endpoint_for_connecting() const
    {
      if (inbound_port)
        return fc::ip::endpoint(inbound_address, inbound_port);
      return fc::optional<fc::ip::endpoint>();
    }

    fc::optional<fc::ip::endpoint> peer_connection::get_endpoint_for_db() const
    {
      if (direction != peer_connection_direction::inbound)
        return get_remote_endpoint();
      // a peer at another address could name a third node's endpoint
      const fc::optional<fc::ip::endpoint> claimed = get_endpoint_for_connecting();
      const fc::optional<fc::ip::endpoint> remote = get_remote_endpoint();
      const auto unmapped = [](const fc::ip::address& a) { return a.is_ipv4_mapped_ipv6() ? a.to_ipv4_address() : a; };
      if (claimed && remote && unmapped(claimed->get_address()) == unmapped(remote->get_address()) &&
          accepts_exchanged_address(*claimed, remote->get_address()))
        return *claimed;
      return fc::optional<fc::ip::endpoint>();
    }

    bool peer_connection::supports_compressed_blocks() const
    {
      return core_protocol_version >= GRAPHENE_NET_PROTOCOL_COMPRESSED_BLOCKS_VERSION;
    }

    bool peer_connection::advertise_blocks_by_block_id() const
    {
      return core_protocol_version >= GRAPHENE_NET_PROTOCOL_ADVERTISE_BLOCKS_BY_BLOCK_ID_VERSION;
    }

    bool peer_connection::requires_alternate_compression_for_block(const std::shared_ptr<full_block_type>& full_block) const
    {
      assert(supports_compressed_blocks());
      if (full_block->has_compressed_block_data())
      {
        // the block is already compressed.  If this is compressed using a dictionary, can the peer understand it?
        const hive::chain::compressed_block_data& compressed_data = full_block->get_compressed_block();
        return compressed_data.compression_attributes.dictionary_number &&
               (!last_available_zstd_compression_dictionary_number ||
                *last_available_zstd_compression_dictionary_number < *compressed_data.compression_attributes.dictionary_number);
      }
      else
      {
        // the block isn't yet compressed.  Find out if this peer will understand compression
        // using the default dictionary we'd use, or if we need to compress without a dictionary
        // for this peer
        std::optional<uint8_t> default_dictionary = full_block->get_best_available_zstd_compression_dictionary_number();
        return default_dictionary && 
               (!last_available_zstd_compression_dictionary_number || 
                *last_available_zstd_compression_dictionary_number < *default_dictionary);
      }
    }

} } // end namespace graphene::net
