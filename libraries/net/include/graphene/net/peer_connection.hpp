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
#pragma once

#include <graphene/net/node.hpp>
#include <graphene/net/peer_database.hpp>
#include <graphene/net/message_oriented_connection.hpp>
#include <graphene/net/stcp_socket.hpp>
#include <graphene/net/config.hpp>

#include <boost/tuple/tuple.hpp>

#include <deque>

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/random_access_index.hpp>
#include <boost/multi_index/tag.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index/hashed_index.hpp>

#include <deque>
#include <queue>
#include <boost/container/deque.hpp>
#include <fc/thread/future.hpp>

namespace graphene { namespace net
  {
    struct firewall_check_state_data
    {
      enum class kind_t
      {
        own_check,   ///< on the peer we asked whether we are reachable
        forwarded,   ///< on the peer we asked to check the node that asked us
        test_dial    ///< on a connection we dialed to check a node for a peer that asked us
      };
      kind_t           kind = kind_t::own_check;

      node_id_t        expected_node_id;
      fc::ip::endpoint endpoint_to_test;

      // if we're coordinating a firewall check for another node, these are the helper
      // nodes we've already had do the test (if this structure is still relevant, that
      // that means they have all had indeterminate results), by node key
      std::set<node_id_t> nodes_already_tested;

      // If we're a just a helper node, this is the node we report back to
      // when we have a result, by node key
      node_id_t        requesting_peer;
    };

    class peer_connection;
    class peer_connection_delegate
    {
    public:
      virtual void on_message(peer_connection* originating_peer,
                              const message& received_message) = 0;
      virtual void on_connection_closed(peer_connection* originating_peer) = 0;
      virtual std::shared_ptr<full_block_type> get_full_block_by_block_id(const block_id_type& block_id) = 0;
      /// @p message_count messages of @p byte_count bytes in all (headers included) went out to a peer in one batched write
      virtual void on_messages_written(size_t /*message_count*/, size_t /*byte_count*/) {}
      /// Looks up the block @p peer asked for as @p requested_item (a block id or a legacy block message hash),
      /// when its turn to be sent is close (see virtual_queued_block_message); null when we don't have it
      virtual std::shared_ptr<full_block_type> get_block_to_send(peer_connection* peer, const item_hash_t& requested_item) = 0;
      /// Whether a transaction id waiting to be advertised to a peer (peer_connection::send_transaction_inventory()) is
      /// still worth advertising: the transaction @p message_hash is still at hand to send if the peer asks for it.
      /// The default keeps every id
      virtual bool is_transaction_to_advertise(const item_hash_t& /*message_hash*/) { return true; }
    };

    class peer_connection;
    typedef std::shared_ptr<peer_connection> peer_connection_ptr;
    class peer_connection : public message_oriented_connection_delegate,
                            public std::enable_shared_from_this<peer_connection>
    {
    public:
      enum class our_connection_state
      {
        disconnected,
        just_connected, // if in this state, we have sent a hello_message
        connection_accepted, // remote side has sent us a connection_accepted, we're operating normally with them
        connection_rejected // remote side has sent us a connection_rejected, we may be exchanging address with them or may just be waiting for them to close
      };
      enum class their_connection_state
      {
        disconnected,
        just_connected, // we have not yet received a hello_message
        connection_accepted, // we have sent them a connection_accepted
        connection_rejected // we have sent them a connection_rejected
      };
      enum class connection_negotiation_status
      {
        disconnected,
        connecting,
        connected,
        accepting,
        accepted,
        hello_sent,
        peer_connection_accepted,
        peer_connection_rejected,
        negotiation_complete,
        closing,
        closed
      };
    private:
      peer_connection_delegate*      _node;
      fc::optional<fc::ip::endpoint> _remote_endpoint;
      // cached once the socket is connected, since the socket can't report it after it is closed
      fc::optional<fc::ip::endpoint> _local_endpoint;
      message_oriented_connection    _message_connection;

    public:
      /* a base class for messages on the queue, to hide the fact that some
       * messages are complete messages and some are only hashes of messages.
       */
      struct queued_message
      {
        fc::time_point enqueue_time;
        fc::time_point transmission_start_time;
        fc::time_point transmission_finish_time;
        /// transaction traffic, which may wait up to the send flush delay to share a socket write
        bool may_wait_for_batch = false;
        /// a block, a block inventory or a fast-confirm's inventory (which approves a block), queued after the block
        /// traffic already queued but ahead of the transaction traffic queued behind that, so it does not wait for
        /// transactions queued before it
        bool is_block_traffic = false;
        /// a request for blocks, whose write is recorded in items_requested_from_peer (see requested_items::record_block_requests_written())
        bool is_block_request = false;
        /// the queue's one message outside GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, which the rest of the queue is
        /// held to without it: one larger than the limit, or a transaction reply larger than its budget, whose queuer
        /// sets it to ask for that place (see send_queueable_message())
        bool outside_queue_limit = false;

        queued_message(fc::time_point enqueue_time = fc::time_point::now()) :
          enqueue_time(enqueue_time)
        {}

        virtual message get_message(peer_connection_delegate* node, peer_connection* peer) = 0;
        /** returns the bytes to write for this message, which stay valid while this object and
         * `built_messages` live; the default builds get_message() and keeps it in `built_messages`
         */
        virtual message_to_write get_message_to_write(peer_connection_delegate* node, peer_connection* peer,
                                                      std::deque<message>& built_messages);
        /** called by the send task while the message is one of the next few to be sent, so whatever it needs
         * before it can be sent can start before its turn comes; may be called more than once
         */
        virtual void prepare(peer_connection_delegate* /* node */, peer_connection* /* peer */) {}
        /** returns roughly the number of bytes of memory the message's body is consuming while it is sitting on the
         * queue, beside the queued object itself (GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES, which the queue adds);
         * the same value for the whole time it is queued
         */
        virtual size_t get_size_in_queue() = 0;
        virtual ~queued_message() {}
      };

    private:

      /* when you queue up a 'real_queued_message', a full copy of the message is
       * stored on the heap until it is sent
       */
      struct real_queued_message : queued_message
      {
        message        message_to_send;
        size_t         message_send_time_field_offset;

        real_queued_message(message message_to_send,
                            size_t message_send_time_field_offset = (size_t)-1) :
          message_to_send(std::move(message_to_send)),
          message_send_time_field_offset(message_send_time_field_offset)
        {}

        message get_message(peer_connection_delegate* node, peer_connection* peer) override;
        /// patches the send time in place and writes the queued copy, so the send makes no further copy
        message_to_write get_message_to_write(peer_connection_delegate* node, peer_connection* peer,
                                              std::deque<message>& built_messages) override;
        size_t get_size_in_queue() override;
      private:
        void patch_send_time();
      };

      /* when you queue up a 'queued_transaction_message', only a reference to the transaction is queued;
       * the bytes written are the transaction's own serialization, shared by every peer it is sent to
       */
      struct queued_transaction_message : queued_message
      {
        std::shared_ptr<full_transaction_type> full_transaction;

        queued_transaction_message(const std::shared_ptr<full_transaction_type>& full_transaction);

        message get_message(peer_connection_delegate* node, peer_connection* peer) override;
        message_to_write get_message_to_write(peer_connection_delegate* node, peer_connection* peer,
                                              std::deque<message>& built_messages) override;
        size_t get_size_in_queue() override;
      };

      /* when you queue up a 'virtual_queued_block_message', we just queue up the id of the block the
       * peer asked for.  The block is looked up through the node only when it is one of the next
       * GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD messages to be sent (prepare()), so a request for
       * many blocks holds their ids, not the blocks.  If we don't have the block then, the peer gets
       * an item_not_available_message in its place.
       */
      struct virtual_queued_block_message : queued_message
      {
        item_hash_t requested_item;
        bool looked_up = false;
        std::shared_ptr<full_block_type> full_block;

        virtual_queued_block_message(const item_hash_t& requested_item) :
          requested_item(requested_item)
        {
          is_block_traffic = true;
        }

        message get_message(peer_connection_delegate* node, peer_connection* peer) override;
        void prepare(peer_connection_delegate* node, peer_connection* peer) override;
        size_t get_size_in_queue() override;
      };


      size_t _total_queued_messages_size = 0;
      /// the part of _total_queued_messages_size taken by the one message, if any, queued or being written outside the
      /// queue's limit (queued_message::outside_queue_limit); the rest of the queue stays within the limit
      size_t _queued_outside_limit_size = 0;
      std::deque<std::unique_ptr<queued_message>> _queued_messages;
      /// queued messages that must not wait for a batch to grow (blocks, sync and control messages)
      size_t _queued_messages_not_waiting_for_batch = 0;
      /// the number of queued messages up to and including the last queued block traffic, where block traffic is queued next
      size_t _queued_block_traffic_end = 0;
      bool _send_queue_limit_exceeded = false; // set once the queue, besides its one message outside the limit, would have grown over GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES
      /// transaction ids to advertise that started waiting together, for the queue to drain below GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES
      struct deferred_transaction_inventory
      {
        fc::time_point deferred_at;
        std::vector<item_hash_t> ids;
      };
      /// oldest first; none is empty
      std::deque<deferred_transaction_inventory> _deferred_transaction_inventory;
      /// fast-confirm ids waiting for the queue to drain below GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES,
      /// whatever replies wait; oldest first, none is empty
      std::deque<deferred_transaction_inventory> _deferred_fast_confirm_inventory;
      /// the ids in both
      size_t _deferred_transaction_inventory_ids = 0;
      /// waiting transaction ids dropped past GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER since they were last logged
      size_t _transaction_inventory_ids_dropped_since_report = 0;
      /// waiting transaction ids dropped as stale (see drop_stale_transaction_inventory()) since they were last logged
      size_t _stale_transaction_inventory_ids_since_report = 0;
      fc::time_point _last_dropped_transaction_inventory_report_time;
      /// requested transactions waiting for the queue to drain below GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES, or,
      /// for one larger than that, for the queue's place outside its limit to be free; oldest first.  Transaction
      /// inventory other than fast-confirms' isn't queued while any wait
      std::deque<std::shared_ptr<full_transaction_type>> _deferred_transaction_replies;
      size_t _deferred_transaction_reply_bytes = 0;
      /// set while the send task writes a batch it took off the queue
      bool _write_in_progress = false;
      /// the start of the minute take_addresses() counts in, and the addresses taken in it
      fc::time_point _address_window_start;
      size_t _addresses_taken_in_window = 0;
      /// when the queue last stopped being empty while no write was in progress
      fc::time_point _send_pending_since;
      fc::future<void> _send_queued_messages_done;
      fc::microseconds _send_flush_delay;
      /// set while the send task waits for transaction traffic to accumulate; fulfilled to end the wait early
      fc::promise<void>::ptr _send_flush_delay_ended;
    public:
      fc::time_point connection_initiation_time;
      fc::time_point connection_closed_time;
      fc::time_point connection_terminated_time;
      peer_connection_direction direction = peer_connection_direction::unknown;
      //connection_state state;
      firewalled_state is_firewalled = firewalled_state::unknown;
      fc::microseconds clock_offset;
      fc::microseconds round_trip_delay;

      our_connection_state our_state = our_connection_state::disconnected;
      bool they_have_requested_close = false;
      their_connection_state their_state = their_connection_state::disconnected;
      /// the peer sent a hello or legacy hello, whatever we made of it
      bool hello_received = false;
      bool we_have_requested_close = false;
      /// we sent the peer an address_request_message it has not answered with an address message yet
      bool addresses_requested = false;

      connection_negotiation_status negotiation_status = connection_negotiation_status::disconnected;
      fc::oexception connection_closed_error;
      /** whether the close described by connection_closed_error is a failure; an unrecorded reason
          means the connection dropped unexpectedly, which is one */
      bool connection_closed_by_failure = true;
      /// on a connection we dialed: its outcome is in the peer database record of the endpoint, its hello exchange
      /// completed (record_completed_hello()), it was rejected as expected, or a failure counted (record_failed_dial()),
      /// once for the dial
      bool dial_outcome_recorded = false;

      fc::time_point get_connection_time()const { return _message_connection.get_connection_time(); }
      fc::time_point get_connection_terminated_time()const { return connection_terminated_time; }

      /// data about the peer node
      /// @{
      /** node_public_key from the hello message, zero-initialized before we get the hello */
      node_id_t        node_public_key;
      /** the unique identifier we'll use to refer to the node with.  zero-initialized before
       * we receive the hello message, at which time it will be filled with either the "node_id"
       * from the user_data field of the hello, or if none is present it will be filled with a
       * copy of node_public_key */
      node_id_t        node_id;
      uint32_t         core_protocol_version = 0;
      std::string      user_agent;
      fc::optional<std::string> graphene_git_revision_sha;
      fc::optional<fc::time_point_sec> graphene_git_revision_unix_timestamp;
      fc::optional<std::string> fc_git_revision_sha;
      fc::optional<fc::time_point_sec> fc_git_revision_unix_timestamp;
      fc::optional<std::string> platform;
      fc::optional<uint32_t> bitness;
      fc::optional<hive::protocol::chain_id_type> chain_id;
      fc::optional<uint8_t> last_available_zstd_compression_dictionary_number;
      /// head block number the peer reported in its hello
      fc::optional<uint32_t> last_known_block_number;

      // for inbound connections, these fields record what the peer sent us in
      // its hello message.  For outbound, they record what we sent the peer
      // in our hello message
      fc::ip::address inbound_address;
      uint16_t inbound_port = 0;
      uint16_t outbound_port = 0;

      // true if the peer sent us a new-style hello (message type 5018),
      // indicating it understands IPv6-aware message types
      bool peer_supports_ipv6 = false;
      /// @}

      typedef std::unordered_map<item_id, fc::time_point, p2p_item_hash> item_to_time_map_type;

      /// blockchain synchronization state data
      /// @{
      uint32_t first_id_block_number = 0; //block number of first item in ids_of_items_being_processed
      uint32_t last_requested_block_number_for_peers_on_this_fork = 0; //one block before starting block number to search peer's ids for sync blocks to fetch
      boost::container::deque<item_hash_t> ids_of_items_to_get; /// id of items in the blockchain that this peer has told us about
      std::set<item_hash_t> ids_of_items_being_processed; /// list of all items this peer has offered use that we've already handed to the client but the client hasn't finished processing
      uint32_t number_of_unfetched_item_ids = 0; /// number of items in the blockchain that follow ids_of_items_to_get but the peer hasn't yet told us their ids
      bool peer_needs_sync_items_from_us = false;
      bool asked_us_for_block_ids = false; ///< whether the peer sent us a fetch_blockchain_item_ids_message on this connection
      bool we_need_sync_items_from_peer = false;
      fc::optional<boost::tuple<std::vector<item_hash_t>, fc::time_point> > item_ids_requested_from_peer; /// we check this to detect a timed-out request and in busy()
      fc::time_point last_sync_item_received_time; /// the time we received the last sync item or the time we sent the last batch of sync item requests to this peer
      std::set<item_hash_t> sync_items_requested_from_peer; /// ids of blocks we've requested from this peer during sync.  fetch from another peer if this peer disconnects
      item_hash_t last_block_delegate_has_seen; /// the hash of the last block  this peer has told us about that the peer knows
      fc::time_point_sec last_block_time_delegate_has_seen;
      bool inhibit_fetching_sync_blocks = false;
      // since when the sync loop passes this peer over, with sync blocks to ask of it, while it holds only our item
      // requests (a transaction or live block fetch); empty when it doesn't.  The end of the last of them, or of one
      // once only transactions are outstanding and GRAPHENE_NET_SYNC_WAIT_FOR_TRANSACTIONS_SEC passed, wakes the loop
      // (see node_impl::on_item_request_ended())
      fc::time_point sync_waits_for_item_requests_since;
      // when sync with this peer last started, or it last sent us a list of ids or delivered us a sync block (see
      // GRAPHENE_NET_STUCK_SYNC_SEC)
      fc::time_point last_sync_progress_time;
      // the long synopses this peer sent us recently (see GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS)
      graphene::net::long_synopses long_synopses_received;
      // a sync block of this peer's was on a fork older than our undo history allows us to switch to: sync blocks are
      // not fetched from it again on this connection, however sync with it restarts (inhibit_fetching_sync_blocks)
      bool on_unreachable_fork = false;
      // this peer delivered a block we rejected while the invalid-block disconnect circuit
      // breaker was suppressing punitive disconnects.  If the chain later stalls, the
      // inactivity sweep revokes the breaker's deferral and disconnects flagged peers
      bool block_rejected_while_breaker_tripped = false;
      // the live blocks of this peer the client refused, and its live and sync blocks it kept unchecked, in the current
      // window of GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC, which started at refused_live_blocks_window_start
      uint32_t refused_live_blocks_in_window = 0;
      uint32_t unchecked_blocks_in_window = 0;
      fc::time_point refused_live_blocks_window_start;
      // see is_block_fetching_deprioritized()
      fc::time_point block_fetching_deprioritized_until;
      // the last time we restarted sync with this peer because our head was stalled (while it
      // advertised blocks far past it, or while it may be ahead of us and nothing we asked for
      // was outstanding; see GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC)
      fc::time_point last_stalled_head_resync_time;
      // the blocks past the grace window this peer advertised since we last restarted sync with it on their account,
      // each further past our head than the last (see GRAPHENE_NET_FAR_AHEAD_ADVERTISEMENTS_BEFORE_RESYNC); the highest
      // number of such a block it advertised on this connection; and when we last restarted sync with it on their
      // account (see GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC)
      uint32_t far_ahead_blocks_advertised = 0;
      uint32_t highest_far_ahead_block_advertised = 0;
      fc::time_point last_far_ahead_resync_time;
      // when this peer last delivered a block that we pushed (not one stored unvalidated on a shorter fork); when it
      // became active if it hasn't yet.  Requests and advertisements cost a peer nothing, so they don't count.  A peer
      // we had that delivered none while a peer expansion found one that does is replaced
      fc::time_point last_useful_data_time;
      // when this peer last relayed us a block or block or transaction inventory, or asked us for block ids or items;
      // when it became active if it hasn't yet.  Keepalives and addresses don't count.  A peer that exchanged nothing
      // for silent_peer_disconnect_timeout while our head is not behind is replaced
      fc::time_point last_item_exchange_time;
      // whether this peer delivered a block that we pushed on this connection: a proven block source, asked for a
      // block before peers that never delivered one (see choose_block_source())
      bool delivered_block = false;
      // how long this peer took to deliver the blocks we asked it for that another peer advertised too: a block's
      // sources are ranked by it, and it says whether the peer is a slow source (see choose_block_source(),
      // is_slow_block_source())
      block_delivery_average block_delivery_time;
      // how many times in a row a block was asked of a slow source once GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS had
      // passed without this peer, which set the measure of slow sources, advertising it (see
      // GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES); back to 0 when it advertises a block within that wait
      uint32_t faster_block_source_waits_missed = 0;
      // the highest number of a block this peer advertised to us that we had already; such advertisements are not
      // recorded in block_inventory_peer_advertised_to_us, but say the peer had the block (see end_peer_expansion())
      uint32_t highest_known_block_advertised = 0;
      // how many transactions this peer delivered on this connection that the chain accepted: the gated minimum's turns
      // go by it (see fetch_turn_order, GRAPHENE_NET_GATED_FETCH_TRANSACTIONS_FOR_NEW_PEERS)
      uint64_t transactions_accepted = 0;
      // transactions this peer delivered that were submitted for validation and whose results are not applied yet
      // (see GRAPHENE_NET_MAX_UNJUDGED_TRANSACTIONS_PER_PEER)
      uint32_t transactions_being_validated = 0;
      // item_not_available answers to items this peer advertised and we asked it for (see unavailable_item_strikes)
      graphene::net::unavailable_item_strikes unavailable_item_strikes;
      // "answered as not available" warnings about this peer's requests are logged at most once per
      // GRAPHENE_NET_NOT_AVAILABLE_WARNING_INTERVAL_SEC; the requests answered so in between are counted in the next one
      fc::time_point last_not_available_warning_time;
      uint32_t not_available_answers_since_warning = 0;
      // transactions this peer asked for that we have and answered as not available (or busy): its replies already
      // waiting were at GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER or GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER
      uint64_t transaction_replies_refused = 0;
      /// @}
      void reset_id_search_for_peer() { last_requested_block_number_for_peers_on_this_fork = first_id_block_number - 1; }
      /// latency timing data
      std::unordered_map< item_hash_t, fc::time_point, p2p_item_hash > pending_item_request_times;
      /// @}

      /// non-synchronization state data
      /// @{
      struct timestamped_item_id
      {
        item_id            item;
        fc::time_point_sec timestamp;
        timestamped_item_id(const item_id& item, const fc::time_point_sec timestamp) :
          item(item),
          timestamp(timestamp)
        {}
      };
      struct timestamp_index{};
      typedef boost::multi_index_container<timestamped_item_id,
                                           boost::multi_index::indexed_by<boost::multi_index::hashed_unique<boost::multi_index::member<timestamped_item_id, item_id, &timestamped_item_id::item>,
                                                                                                            p2p_item_hash >,
                                                                          boost::multi_index::ordered_non_unique<boost::multi_index::tag<timestamp_index>,
                                                                                                                 boost::multi_index::member<timestamped_item_id, fc::time_point_sec, &timestamped_item_id::timestamp> > > > timestamped_items_set_type;
      // blocks only: what the peer knows of transactions is in the node's transaction_inventory, under this slot,
      // which the peer holds while it is an active connection
      timestamped_items_set_type block_inventory_peer_advertised_to_us;
      timestamped_items_set_type block_inventory_advertised_to_peer;
      std::optional<transaction_inventory::slot_type> transaction_inventory_slot;
      // transactions this peer advertised while its inventory of advertisements to us was full; they are recorded
      // (and fetched) once it has room, or dropped when they get too old to still be in the peer's cache.  Kept
      // per peer, in the order they came: unlike the inventory, it is empty unless the peer floods us
      timestamped_items_set_type transaction_inventory_deferred;
      // advertisements we couldn't record since the last report: deferred are in transaction_inventory_deferred,
      // dropped are gone (deferred list full, deferred too long, or block advertisements over the limit)
      uint32_t inventory_advertisements_deferred_since_report = 0;
      uint32_t inventory_advertisements_dropped_since_report = 0;
      fc::time_point last_inventory_limit_report_time;
      // transactions requested from this peer since the last p2p statistics report
      uint64_t transactions_requested_since_report = 0;

      requested_items items_requested_from_peer;  /// items we've requested from this peer during normal operation.  fetch from another peer if this peer disconnects
      /// items in the node's list of items to fetch that this peer advertised, to choose from once it can take a request
      fetch_candidate_queue fetch_candidates;
      /// sizes the transaction requests we send this peer and bounds those outstanding (see transaction_size_estimate)
      transaction_size_estimate received_transaction_size;
      uint32_t compressed_blocks_received_from_peer = 0;   // fields to track which peers are sending us compressed vs uncompressed blocks
      uint32_t uncompressed_blocks_received_from_peer = 0;
      /// @}

      // until when we ask this peer for no transactions: it answered item_not_available for transactions it
      // advertised (see unavailable_item_strikes)
      fc::time_point transaction_fetching_inhibited_until;
      // it answered item_busy_message for a transaction we asked it for: we ask it for no more transactions until it
      // delivers one, as its replies to us are backed up
      bool transaction_replies_backlogged = false;
      // how long it kept transactions we asked for before answering busy, recently (see transaction_busy_time)
      graphene::net::transaction_busy_time transaction_busy_time;
      // what the peer said in its hello: it understands item_busy_message (GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY)
      bool understands_item_busy = false;
      // what the peer said in its hello: its transaction cache keeps items for a fixed time
      // (GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME)
      bool keeps_transactions_by_time = false;
      // when this peer last advertised transactions to us while we were at live sync (see idle_block_source())
      fc::time_point last_transaction_advertisement_time;
      /// how many of the @p offered addresses of an address message from this peer received at @p now are taken: at
      /// most GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE, and GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE in a minute
      size_t take_addresses(size_t offered, fc::time_point now);

      uint32_t last_known_fork_block_number = 0;

      fc::future<void> accept_or_connect_task_done;

      /// owned by the connection; deleted with it
      firewall_check_state_data *firewall_check_state = nullptr;
#ifndef NDEBUG
    private:
      fc::thread* _thread = nullptr;
      unsigned _send_message_queue_tasks_running = 0; // temporary debugging
#endif
      bool _currently_handling_message = false; // true while we're in the middle of handling a message from the remote system
    private:
      peer_connection(peer_connection_delegate* delegate);
      void destroy(const char* caller);
    public:
      static peer_connection_ptr make_shared(peer_connection_delegate* delegate); // use this instead of the constructor
      virtual ~peer_connection();

      fc::tcp_socket& get_socket();
      void accept_connection();
      void connect_to(const fc::ip::endpoint& remote_endpoint, fc::optional<fc::ip::endpoint> local_endpoint = fc::optional<fc::ip::endpoint>());

      void on_message(message_oriented_connection* originating_connection, const message& received_message) override;
      void on_connection_closed(message_oriented_connection* originating_connection) override;

      /** queues the message; one that would take the queue over GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES closes
       * the connection instead, unless nothing is queued or being written: a single message is always accepted into an
       * empty queue whatever its size, and the messages queued while it waits or is written are held to the limit
       * without it.  Each message counts GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES beside its get_size_in_queue().
       * Returns whether the message was queued: false once the queue passed its limit, by this message or before
       */
      bool send_queueable_message(std::unique_ptr<queued_message>&& message_to_send);
      /// queues the block the peer asked for as @p requested_item; it is looked up shortly before it is sent
      void send_block_message(const item_hash_t& requested_item);
      /// sends a trx_message for the transaction, written from its cached serialization without a per-peer copy
      void send_transaction_message(const std::shared_ptr<full_transaction_type>& full_transaction);
      /** sends the transaction as the reply to the peer's request for it, after the replies sent before it; it waits
       * outside the send queue while the queue holds more than GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES with
       * it, and is queued alone once the queue is empty, so replies never close the connection by taking the queue over
       * its limit, even a transaction larger than the limit (one may be up to maximum_block_size - 256 bytes, which
       * the witnesses may vote over GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES).  Returns false, sending
       * nothing, when GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER replies are waiting already, or waiting
       * with it would take more than GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER
       */
      bool send_transaction_reply(const std::shared_ptr<full_transaction_type>& full_transaction);
      /// the bytes of the transactions waiting to be queued by send_transaction_reply()
      size_t get_deferred_transaction_reply_bytes() const { return _deferred_transaction_reply_bytes; }
      /// while anything is queued or being written, when that started or bytes were last written to the socket,
      /// whichever is later; fc::time_point::maximum() while nothing is.  Replies and inventory waiting outside the
      /// queue (send_transaction_reply(), send_transaction_inventory()) are queued whenever the queue empties, so
      /// while any wait the queue is not empty and this is their progress too
      fc::time_point get_send_progress_time() const;
      /// queues the message; a transaction inventory is sent as send_transaction_inventory() sends its ids
      void send_message(const message& message_to_send, size_t message_send_time_field_offset = (size_t)-1);
      /** advertises the transactions @p ids to the peer, in inventory messages of at most
       * GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_IDS_PER_MESSAGE ids each.  The ids wait outside the send queue while it
       * has no room for them within GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES, so inventory never closes
       * the connection; as it drains, each message takes as many as there is room for, from the newest call's ids
       * first, so new ids don't wait behind a backlog, and the ids of one call in their order, so a transaction is
       * advertised after those it depends on.  Waiting ids are dropped once they are older than
       * GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS or the delegate no longer has their transaction
       * (peer_connection_delegate::is_transaction_to_advertise()), and the oldest when more than
       * GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER wait.  None is queued while a requested
       * transaction waits (send_transaction_reply())
       */
      void send_transaction_inventory(const std::vector<item_hash_t>& ids);
      /** advertises the fast-confirm transactions @p ids to the peer as send_transaction_inventory() does, except that
       * they are queued while replies wait too, within GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES, and
       * ahead of the transaction traffic already queued (as block traffic is), so a peer whose requested transactions
       * fill the queue still learns of them at once.  Past GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER
       * waiting ids, these are dropped only once no other waiting ids are left to drop
       */
      void send_fast_confirm_inventory(const std::vector<item_hash_t>& ids);
      void send_item(const item_id& item_to_send);
      /// Lets queued transaction traffic wait up to `delay` (measured from the oldest queued message) so
      /// more of it goes out in one socket write; any other queued message, or a full batch, ends the
      /// wait at once.  Zero, the default, writes as soon as the send task runs
      void set_send_flush_delay(fc::microseconds delay);
      void close_connection();
      void destroy_connection(const char* caller);
      /// see message_oriented_connection::allow_full_size_messages()
      void allow_full_size_messages();
      /// Records why the connection is closing, and whether that is a failure of the peer, unless a
      /// reason is already recorded; the first reason (a rejection, or whichever side asked to close
      /// first) is the one worth keeping
      void record_connection_closed_error(const fc::exception& reason, bool is_failure);
      /// The recorded closing reason, or "lost connection to peer" when neither side gave one
      fc::exception get_connection_closed_reason() const;
      /// Stores the closing reason in the peer's database record, and marks the record failed only
      /// when the close was a failure rather than a deliberate or graceful disconnect
      void record_connection_closed_in(potential_peer_record& record) const;

      uint64_t get_total_bytes_sent() const;
      uint64_t get_total_bytes_received() const;

      fc::time_point get_last_message_sent_time() const;
      fc::time_point get_last_message_received_time() const;
      /// the block message (compressed or not) being read from the peer, if one is: see message_oriented_connection::get_message_in_progress()
      const message_in_progress* get_block_message_in_progress() const;

      fc::optional<fc::ip::endpoint> get_remote_endpoint() const;
      fc::optional<fc::ip::endpoint> get_local_endpoint() const;
      void set_remote_endpoint(fc::optional<fc::ip::endpoint> new_remote_endpoint);

      bool busy() const;
      bool idle() const;
      /// Whether the peer ranks as idle when we choose whom to ask for a block (see choose_block_source()): nothing is
      /// outstanding with it, and it advertised transactions to us within the last GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES
      /// before @p now.  A peer that advertises only blocks is never asked for transactions, so having nothing
      /// outstanding says nothing about it, and it would otherwise outrank the relays we keep busy
      bool idle_block_source(fc::time_point now) const;
      /// Whether the fetch loop may send the peer another request: nothing but transactions is outstanding with it.
      /// Transactions are then requested only as far as received_transaction_size.transactions_to_request() allows
      bool can_take_item_request() const;
      bool is_currently_handling_message() const;

      bool is_transaction_fetching_inhibited() const;
      /// Whether we ask this peer for a block only if no other peer offered it (see choose_block_source()):
      /// it sent us a block copy whose body did not match its header and the block-body-mismatch circuit
      /// breaker kept it connected, or it answered item_not_available for a block it advertised, or kept us
      /// waiting for one past its request's deadline (see block_request_deadline()), or its copy completed past it.
      /// Lasts until restore_block_fetching_priority() (a block we pushed, or a copy of one we accepted already, that
      /// arrived within its deadline) or, if the peer delivers neither, for GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC,
      /// so a peer demoted once is not held back forever
      bool is_block_fetching_deprioritized() const;
      void deprioritize_block_fetching();
      /// called once the peer delivered a block we accepted, or a copy of one we accepted from another peer in time
      void restore_block_fetching_priority();
      fc::sha512 get_shared_secret() const;
      /// expires the peer's block inventory and deferred transaction advertisements
      void clear_old_inventory();
      void defer_transaction_advertisement(const item_id& item);
      /// whether this is a connection we dialed only to check whether a node accepts connections, for a peer that asked us
      bool performing_firewall_check() const;
      fc::optional<fc::ip::endpoint> get_endpoint_for_connecting() const;
      /// the endpoint the peer's record is kept under: the one we dialed, or the one an inbound peer says it listens
      /// at, when that is at the address it connected from and accepts_exchanged_address() takes it
      fc::optional<fc::ip::endpoint> get_endpoint_for_db() const;

      bool supports_compressed_blocks() const;
      bool advertise_blocks_by_block_id() const;
      bool requires_alternate_compression_for_block(const std::shared_ptr<full_block_type>& full_block) const;
    private:
      void send_queued_messages_task();
      /// queues the deferred transaction replies the queue has room for, and the oldest whatever its size if the queue
      /// is empty (nothing queued or being written); true only if it queued any, so false when the queue refused the first
      bool queue_deferred_transaction_replies();
      /// queues inventories of the waiting fast-confirm ids, and then, while no reply waits, of the other waiting
      /// transaction ids, as queue_waiting_transaction_inventory() does; true only if it queued any
      bool queue_deferred_transaction_inventory();
      /// queues inventories of the ids in @p waiting, the newest call's first and each call's in order, while the queue
      /// has room for any: below GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES without its message outside
      /// the limit and ahead of the queued transaction traffic for @p fast_confirms, else below
      /// GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES with it, at the back; true only if it queued any
      bool queue_waiting_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, bool fast_confirms);
      /// adds @p ids to @p waiting, queues what fits, and drops the oldest waiting ids past
      /// GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER, the other ids before the fast-confirm ones
      void defer_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, const std::vector<item_hash_t>& ids);
      /// drops up to @p count of the oldest ids in @p waiting; returns how many of @p count were left to drop
      size_t drop_oldest_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, size_t count);
      /// drops the ids in @p waiting that started waiting before @p oldest_to_keep
      void drop_stale_transaction_inventory(std::deque<deferred_transaction_inventory>& waiting, fc::time_point oldest_to_keep);
      /// logs, at most once per GRAPHENE_NET_DROPPED_TRANSACTION_INVENTORY_REPORT_INTERVAL_SEC, the waiting transaction ids dropped since the last time
      void report_dropped_transaction_inventory();
      bool send_flush_wait_is_over() const;
      /// waits, while transaction traffic alone is queued, for more of it up to the send flush delay; returns at once if nothing is queued
      void wait_for_transaction_batch_to_grow();
      /// what @p queued counts in the queue's size: its body and GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES
      static size_t counted_size_in_queue(queued_message& queued);
      /// appends the message's bytes to messages_to_write and returns true, or logs and returns false if it cannot be built
      bool build_queued_message(queued_message& message_to_build, size_t queue_position,
                                std::vector<message_to_write>& messages_to_write, std::deque<message>& built_messages);
      /// the block requests among the first @p written_count messages of @p batch were written to the socket just now
      void record_block_requests_written(const std::vector<std::unique_ptr<queued_message>>& batch, size_t written_count);
      void accept_connection_task();
      void connect_to_task(const fc::ip::endpoint& remote_endpoint);
    };
    typedef std::shared_ptr<peer_connection> peer_connection_ptr;

 } } // end namespace graphene::net

// not sent over the wire, just reflected for logging
FC_REFLECT_ENUM(graphene::net::peer_connection::our_connection_state, (disconnected)
                                                                 (just_connected)
                                                                 (connection_accepted)
                                                                 (connection_rejected))
FC_REFLECT_ENUM(graphene::net::peer_connection::their_connection_state, (disconnected)
                                                                   (just_connected)
                                                                   (connection_accepted)
                                                                   (connection_rejected))
FC_REFLECT_ENUM(graphene::net::peer_connection::connection_negotiation_status, (disconnected)
                                                                          (connecting)
                                                                          (connected)
                                                                          (accepting)
                                                                          (accepted)
                                                                          (hello_sent)
                                                                          (peer_connection_accepted)
                                                                          (peer_connection_rejected)
                                                                          (negotiation_complete)
                                                                          (closing)
                                                                          (closed) )

FC_REFLECT( graphene::net::peer_connection::timestamped_item_id, (item)(timestamp));
