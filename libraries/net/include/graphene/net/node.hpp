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

#include <graphene/net/config.hpp>
#include <graphene/net/core_messages.hpp>
#include <graphene/net/message.hpp>
#include <graphene/net/message_oriented_connection.hpp>
#include <graphene/net/node_configuration.hpp>
#include <graphene/net/peer_database.hpp>

#include <hive/protocol/types.hpp>

#include <fc/exception/exception.hpp>
#include <fc/thread/future.hpp>
#include <fc/time.hpp>
#include <fc/variant_object.hpp>

#include <boost/container/small_vector.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index/tag.hpp>

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace appbase {
  class application;
}

namespace hive { namespace chain {
  class blockchain_worker_thread_pool;
} }

namespace graphene { namespace net {

  using fc::variant_object;
  using hive::protocol::chain_id_type;

  class peer_connection;
  typedef std::shared_ptr<peer_connection> peer_connection_ptr;

  namespace detail
  {
    class node_impl;
    struct node_impl_deleter
    {
      void operator()(node_impl*);
    };
  }

  // during network development, we need to track message propagation across the network
  // using a structure like this:
  struct message_propagation_data
  {
    fc::time_point received_time;
    fc::time_point validated_time;
    node_id_t originating_peer;
  };

  /// What node_delegate::handle_block() did with a block it did not reject
  enum class block_handling_result
  {
    applied,        ///< the block extended our current chain
    switched_forks, ///< the block made us switch to the fork it is on
    ignored,        ///< the block was stored on a shorter fork without being validated
    /// the block was stored without its producer checked, as it doesn't link yet or a rule of the check of blocks of
    /// other branches that depends on the state doesn't let it pass, or dropped: it is not relayed, and it says nothing
    /// about the peer
    kept_unchecked,
    /// the block was not stored, and is not to be fetched again: its producer signature didn't match on our head, it
    /// completed a branch we don't switch to, or its branch can't be switched to.  It is not relayed, and it says
    /// nothing about the peer
    refused,
    /// as refused, as it can't be valid on the branch it is on (a signature no key is recovered from, an unknown
    /// witness, a slot not after its parent's, another witness's slot in the first two schedule groups after the
    /// fork point): a live copy says nothing about the peer, which may have relayed it unchecked, while a peer that
    /// delivered it for sync listed it as part of its chain and is banned (GRAPHENE_NET_REFUSED_PRODUCER_PEER_BAN_SEC)
    refused_producer
  };

  /**
   * Called exactly once, from the thread that validated it, when a transaction handed over by
   * node_delegate::submit_transaction() has been validated.  @p error is null if the transaction was accepted.
   * @p relay says whether an accepted transaction is to be advertised to the other peers: the client accepts some
   * it would rather not spread, such as one its pending pool is about to drop.  Either way the node counts an
   * accepted transaction as received, so it doesn't fetch it again.  @p ignored says the client neither accepted nor
   * refused it (a fast-confirm that changes nothing): the node doesn't relay it or fetch it again, and doesn't count
   * it as a delivery of the peer that sent it.
   * It must not block.
   */
  typedef std::function<void(const fc::exception_ptr& error, bool relay, bool ignored)> transaction_validated_callback;

  /**
   * Called by the client with a transaction it accepted earlier without relaying it (transaction_validated_callback),
   * once it no longer holds it: @p released once it wants it relayed, and the node then advertises it to its peers;
   * not released once it dropped it without relaying it (it was included in a block, expired, failed or was trimmed),
   * and the node then stops keeping its inventory record for its release.  It may be called from any thread, also
   * after the node closed, and does not block.
   */
  typedef std::function<void(const std::shared_ptr<full_transaction_type>& full_transaction, bool released)> transaction_release_callback;

  /// The client's pending transaction pool: how many bytes of transactions it holds and the transaction fetch gate's threshold
  struct pending_transaction_pool_size
  {
    uint64_t pending_bytes = 0;
    uint64_t gate_threshold_bytes = 0; ///< no gate when 0, the default (p2p-transaction-fetch-gate-threshold)
  };

  /**
   * Whether @p pool holds more than its gate threshold, so that the node requests only the minimum of transactions per
   * pass.  The pool counts transactions from every source.  API submissions are not limited by max-mempool-size (only
   * the reapply after a block drops what exceeds it), so while API inflow keeps the pool above the threshold after
   * every block the node fetches, and so relays, only that minimum of transactions from its peers, for as long as
   * that inflow lasts.  Blocks are fetched as always, and the node's own transactions are still broadcast.
   */
  bool is_transaction_fetching_gated(const pending_transaction_pool_size& pool);

  /**
   * The node-wide transaction fetch gate (is_transaction_fetching_gated()) for one pass of choosing what to
   * request from peers, and whether it actually kept any peer from being asked for transactions in that pass.
   *
   * While the gate is open it also bounds what the pass requests by the headroom below the threshold: the
   * threshold less the pool's published size and the bytes of transactions already on their way into the pool
   * (requested but not received, or received but not yet validated).  The published size changes only once the
   * chain has processed what it was handed, so without this bound every peer's window would be requested at once
   * whenever the pool fell just below the threshold, and the pool would overshoot it by all of them.  A pass may
   * go past the headroom by at most one transaction.
   *
   * Whether closed or out of headroom, the gate lets a pass request @p minimum_transactions in all, so transactions
   * it can't tell apart before fetching them, such as fast-confirms, keep flowing however full the pool is, and the
   * bytes estimated to be on their way can't hold an empty pool at no fetching at all.  fetch_minimum_schedule says
   * which passes get a minimum.
   *
   * One peer's share of the headroom is bounded too (peer_share()): within the headroom a peer is asked for another
   * transaction only while the bytes expected of what is outstanding with it are below that share, so a few peers
   * can't hold all of it.
   */
  class transaction_fetch_gate
  {
  public:
    transaction_fetch_gate(const pending_transaction_pool_size& pool, uint64_t bytes_on_their_way,
                           size_t minimum_transactions = GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH);

    /**
     * How many transactions to request from a peer whose window has room for @p window: @p window, or none while
     * the gate is closed or no headroom is left and the pass has requested its minimum (until then
     * may_request_more() bounds what the pass takes).  The gate holds transactions back only when there was room
     * to request them and @p has_candidates (called as `bool()`, only then, and only until one peer has been found
     * to have some) says the peer has a transaction candidate that would have been requested.
     */
    template<typename HasCandidates>
    size_t transactions_to_request(size_t window, HasCandidates&& has_candidates)
    {
      if (may_request_any())
        return window;
      if (window > 0 && !withheld() && has_candidates())
        record_withheld();
      return 0;
    }

    /**
     * Whether the pass may request another transaction from a peer: false once the requests recorded with
     * record_request() have used up the headroom, or the gate is closed, and the pass has requested its minimum.
     * The gate withholds a transaction only when @p has_candidates (called as `bool()`, only then, and only until
     * one peer has been found to have some) says the peer has one that would have been requested.
     */
    template<typename HasCandidates>
    bool may_request_more(HasCandidates&& has_candidates)
    {
      if (may_request_any())
        return true;
      if (!withheld() && has_candidates())
        record_withheld();
      return false;
    }

    /// Whether the next transaction the pass may request is one of its minimum rather than within the headroom
    bool next_request_is_minimum() const { return _closed || _headroom == 0; }

    /// Counts a transaction of @p expected_bytes requested in this pass against the headroom and the minimum
    void record_request(uint64_t expected_bytes);

    /**
     * The bytes of transactions expected to be outstanding with one peer below which it may be asked for another
     * transaction within the headroom: GRAPHENE_NET_MAX_TRANSACTION_FETCH_HEADROOM_PERCENT_PER_PEER of the threshold,
     * at least 1, so a peer with nothing outstanding can always take one; no limit (the maximum) when the gate is
     * disabled.  The minimum is not bounded by it.
     */
    uint64_t peer_share() const { return _peer_share; }

    bool closed() const { return _closed; }
    /// whether the closed gate withheld any transactions in this pass
    bool held_back() const { return _held_back; }
    /// whether the open gate withheld any transactions in this pass because the headroom was used up
    bool bounded() const { return _bounded; }
    /// whether the pass requested any transaction of its minimum (next_request_is_minimum())
    bool requested_minimum() const { return _requested_minimum; }

  private:
    bool may_request_any() const { return (!_closed && _headroom > 0) || _requested < _minimum; }
    bool withheld() const { return _held_back || _bounded; }
    void record_withheld();

    bool _closed;
    uint64_t _headroom; ///< no limit (the maximum) when the gate is disabled
    uint64_t _peer_share;
    size_t _minimum;
    size_t _requested = 0;
    bool _held_back = false;
    bool _bounded = false;
    bool _requested_minimum = false;
  };

  /**
   * Which fetch passes may request the transaction fetch gate's minimum (GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH):
   * a pass that begins at least @p interval after the last one that requested some of its minimum
   * (transaction_fetch_gate::requested_minimum()).  Passes run whenever inventory, a reply or a block arrives, at most
   * every p2p-fetch-items-minimum-interval-us, so a minimum on every pass would make a gated node ask for a
   * transaction or two at a time, hundreds of times a second, each reply waking the loop again.
   */
  class fetch_minimum_schedule
  {
  public:
    explicit fetch_minimum_schedule(fc::microseconds interval) : _interval(interval) {}

    /// The minimum to give the gate of a pass that begins at @p pass_start
    size_t minimum_for_pass(fc::time_point pass_start) const
    {
      return is_due(pass_start) ? GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH : 0;
    }

    /**
     * Records the pass that began at @p pass_start with @p gate, and returns when the next pass whose gate gets a
     * minimum is due: @p interval after the last pass that requested some of its minimum.  A pass that was due one
     * and requested none leaves the next pass due at once, so a transaction advertised to an idle gated node right
     * after it waits for no interval.  A gate that withholds has requested its minimum, so it is checked again no
     * sooner than an interval later.
     */
    fc::time_point record_pass(const transaction_fetch_gate& gate, fc::time_point pass_start);

  private:
    bool is_due(fc::time_point pass_start) const { return pass_start - _last_minimum >= _interval; }

    fc::microseconds _interval;
    fc::time_point _last_minimum = fc::time_point::min();
  };

  /**
   * Decides when to warn that items to fetch were removed because they expired.  A node whose transaction fetch
   * gate withholds no transactions warns on every call that removed some.  While the gate withholds them, closed or
   * bounded by its headroom (transaction_fetch_gate::closed(), transaction_fetch_gate::bounded()), advertised
   * transactions expire unfetched on pass after pass, so from a pass that withheld them until @p interval after it
   * the limiter warns at most once per @p interval, with the sum since the last warning.  Passes that withhold
   * nothing in between (a pass whose headroom was enough) do not end that.
   */
  class fetch_expiry_warning_limiter
  {
  public:
    explicit fetch_expiry_warning_limiter(fc::microseconds interval);

    /// Records @p expired items removed by a pass at @p now that @p withheld transactions or not; returns how many to warn about now, if any
    std::optional<size_t> record(size_t expired, bool withheld, fc::time_point now);

  private:
    fc::microseconds _interval;
    size_t _unreported = 0;
    fc::time_point _last_warning;
    std::optional<fc::time_point> _last_withheld;
  };

   /**
    *  @class node_delegate
    *  @brief used by node reports status to client or fetch data from client
    */
   #define  DEFAULT_MAX_BLOCK_IDS_TO_FETCH 10000
   class node_delegate
   {
      public:
         virtual ~node_delegate(){}


        /*
          New `chain_id` is needed during switching from HF23 into HF24,
          because some nodes can be after HF24, some nodes can be before HF24.

          In such case a communication between "before-HF24"-node and "after-HF24"-node is impossible,
          because 'chain_id' for such nodes is different.

          The simplest solution is softening a condition regarding 'chain_id'( see usage in 'node_impl::on_hello_message' method ).
        */
         virtual hive::protocol::chain_id_type get_new_chain_id() const = 0;
         virtual hive::protocol::chain_id_type get_chain_id() const = 0;

         /**
          *  If delegate has the item, the network has no need to fetch it.
          *  The node asks only about blocks, from its own thread, so the answer must not wait for the chain's lock;
          *  for any other item type the delegate may answer false.
          */
         virtual bool has_item( const net::item_id& id ) = 0;

         /**
          *  Whether the delegate has the block @p block_id, but without its producer checked
          *  (block_handling_result::kept_unchecked), so it is not advertised.  Answered as has_item() is.
          */
         virtual bool is_unchecked_block( const item_hash_t& block_id ) = 0;

         /**
          *  @brief Called when a new block comes in from the network
          *
          *  @param sync_mode true if the message was fetched through the sync process, false during normal operation
          *  @returns whether the block was applied, made the blockchain switch forks, or was only stored
          *           on a shorter fork (and therefore not validated)
          *
          *  @throws block_body_mismatch_exception if the block's transactions don't match the merkle root
          *          in its header (only this copy is bad, the block id itself may be genuine)
          *  @throws exception if error validating the item, otherwise the item is
          *          safe to broadcast on.
          */
         virtual block_handling_result handle_block(const std::shared_ptr<full_block_type>& full_block, bool sync_mode) = 0;

         /**
          *  @brief Called when a new transaction comes in from the network; hands it over for validation
          *         without waiting for the result
          *
          *  Transactions are validated in the order they are submitted, but for fast-confirms, which the client may
          *  validate ahead of the others.  Once one is validated, @p on_validated is called; if it reports no error,
          *  the transaction is safe to broadcast on.  @p originating_peer is the node key of the peer that delivered it,
          *  which its hello proved (not the node id the hello carries, which is not signed)
          *
          *  @throws exception if the transaction can't be submitted (e.g. the client is shutting down);
          *          @p on_validated is not called then
          */
         virtual void submit_transaction(const std::shared_ptr<full_transaction_type>& full_transaction,
                                         const node_id_t& originating_peer,
                                         transaction_validated_callback on_validated) = 0;

         /**
          *  @brief Called when a new message comes in from the network other than a
          *         block or a transaction.  Currently there are no other possible
          *         messages, so this should never be called.
          *
          *  @throws exception if error validating the item, otherwise the item is
          *          safe to broadcast on.
          */
         virtual void handle_message(const message& message_to_process) = 0;

         /**
          *  Assuming all data elements are ordered in some way, this method should
          *  return up to limit ids that occur *after* from_id.
          *  On return, remaining_item_count will be set to the number of items
          *  in our blockchain after the last item returned in the result,
          *  or 0 if the result contains the last item in the blockchain
          */
         virtual std::vector<item_hash_t> get_block_ids(const std::vector<item_hash_t>& blockchain_synopsis,
                                                        uint32_t& remaining_item_count,
                                                        uint32_t limit = DEFAULT_MAX_BLOCK_IDS_TO_FETCH) = 0;

         /**
          *  Given the block id, return the block itself
          *  returns nullptr if the block is not present in our blockchain/fork database
          */
         virtual std::shared_ptr<full_block_type> get_full_block(const block_id_type&) = 0;

         /**
          * Returns a synopsis of the blockchain used for syncing.
          * This consists of a list of selected item hashes from our current preferred
          * blockchain, exponentially falling off into the past.  Horrible explanation.
          *
          * If the blockchain is empty, it will return the empty list.
          * If the blockchain has one block, it will return a list containing just that block.
          * If it contains more than one block:
          *   the first element in the list will be the hash of the highest numbered block that
          *       we cannot undo
          *   the second element will be the hash of an item at the half way point in the undoable
          *       segment of the blockchain
          *   the third will be ~3/4 of the way through the undoable segment of the block chain
          *   the fourth will be at ~7/8...
          *     &c.
          *   the last item in the list will be the hash of the most recent block on our preferred chain
          */
         virtual std::vector<item_hash_t> get_blockchain_synopsis(const item_hash_t& reference_point,
                                                                  uint32_t number_of_blocks_after_reference_point) = 0;

         /**
          *  Call this after the call to handle_message succeeds.
          *
          *  @param item_type the type of the item we're synchronizing, will be the same as item passed to the sync_from() call
          *  @param item_count the number of items known to the node that haven't been sent to handle_item() yet.
          *                    After `item_count` more calls to handle_item(), the node will be in sync
          */
         virtual void     sync_status( uint32_t item_type, uint32_t item_count ) = 0;

         /**
          *  Call any time the number of connected peers changes.
          */
         virtual void     connection_count_changed( uint32_t c ) = 0;

         virtual uint32_t get_block_number(const item_hash_t& block_id) = 0;

         /**
          * Returns the time a block was produced (if block_id = 0, returns genesis time).
          * If we don't know about the block, returns time_point_sec::min()
          */
         virtual fc::time_point_sec get_block_time(const item_hash_t& block_id) = 0;

         /** returns graphene::blockchain::now() */
         virtual fc::time_point_sec get_blockchain_now() = 0;

         virtual item_hash_t get_head_block_id() const = 0;

         /** returns the number of the last irreversible block; blocks at or below this height
          * that are not on our chain can never become part of it */
         virtual uint32_t get_last_irreversible_block_num() const = 0;

         /** returns the number of the oldest block we can provide to peers; it is 1 unless older
          * blocks have been pruned from our block log */
         virtual uint32_t get_tail_block_num() const = 0;

         /** returns true when our head block is recent enough to consider us in live sync rather
          * than catching up with the network. It is evaluated on every call, so unlike the
          * chain's own switch to live mode it becomes false again when we fall behind */
         virtual bool is_at_live_sync() = 0;

         /** returns the size of the pending transaction pool. Called from the p2p thread often, so it must not block:
          * it returns the size as last published by the client, never a size from the middle of applying a block */
         virtual pending_transaction_pool_size get_pending_transaction_pool_size() const = 0;

         /** returns the size of the largest transaction the chain accepts now (the voted maximum block size less 256), 0
          * while it is not known. Called from the p2p thread, so it must not block */
         virtual uint32_t get_maximum_transaction_size() const = 0;

         /** called once the delegate is set, with the function through which the client releases or drops the
          * transactions it held (transaction_release_callback) */
         virtual void set_transaction_release_callback(transaction_release_callback release) = 0;

         virtual uint32_t estimate_last_known_fork_from_git_revision_timestamp(uint32_t unix_timestamp) const = 0;

         virtual void error_encountered(const std::string& message, const fc::oexception& error) = 0;

         virtual std::deque<block_id_type>::const_iterator find_first_item_not_in_blockchain(const std::deque<block_id_type>& item_hashes_received) = 0;
   };

   /**
    *  Information about connected peers that the client may want to make
    *  available to the user.
    */
   struct peer_status
   {
      uint32_t         version;
      fc::ip::endpoint host;
      /** info contains the fields required by bitcoin-rpc's getpeerinfo call, we will likely
          extend it with our own fields. */
      fc::variant_object info;
   };

   /**
    *  @class node
    *  @brief provides application independent P2P broadcast and data synchronization
    *
    *  Unanswered questions:
    *    when does the node start establishing network connections and accepting peers?
    *    we don't have enough info to start synchronizing until sync_from() is called,
    *    would we have any reason to connect before that?
    */
   class node : public std::enable_shared_from_this<node>
   {
      public:
        node(const std::string& user_agent, appbase::application& app, hive::chain::blockchain_worker_thread_pool& thread_pool);
        virtual ~node();

        void close();

        void set_node_delegate(node_delegate* del);

        void load_configuration(const fc::path& configuration_directory);

        virtual void listen_to_p2p_network(std::function<bool()> break_callback);
        virtual void connect_to_p2p_network();

        /**
         *  Add endpoint to internal level_map database of potential nodes
         *  to attempt to connect to.  This database is consulted any time
         *  the number connected peers falls below the target.
         */
        void add_node(const fc::ip::endpoint& ep);

        /**
         *  Attempt to connect to the specified endpoint immediately.
         */
        virtual void connect_to_endpoint( const fc::ip::endpoint& ep );

        /**
         *  Specifies the network interface and port upon which incoming
         *  connections should be accepted.
         */
        void listen_on_endpoint(const fc::ip::endpoint& ep, bool wait_if_not_available);

        /**
         *  Call with true to enable listening for incoming connections
         */
        void accept_incoming_connections(bool accept);

        /**
         *  Specifies the port upon which incoming connections should be accepted.
         *  @param port the port to listen on
         *  @param wait_if_not_available if true and the port is not available, enter a
         *                               sleep and retry loop to wait for it to become
         *                               available.  If false and the port is not available,
         *                               just choose a random available port
         */
        void listen_on_port(uint16_t port, bool wait_if_not_available);

        /**
         * Returns the endpoint the node is listening on.  This is usually the same
         * as the value previously passed in to listen_on_endpoint, unless we
         * were unable to bind to that port.
         */
        virtual fc::ip::endpoint get_actual_listening_endpoint() const;

        /**
         *  @return a list of peers that are currently connected.
         */
        std::vector<peer_status> get_connected_peers() const;

        /** return the number of peers we're actively connected to */
        virtual uint32_t get_connection_count() const;

        /**
         *  Add message to outgoing inventory list, notify peers that
         *  I have a message ready.
         */
        virtual void broadcast(const std::shared_ptr<full_block_type>& full_block);
        virtual void broadcast(const std::shared_ptr<hive::chain::full_transaction_type>& full_transaction);

        /**
         *  As broadcast(), but returns at once instead of waiting for the node's thread, for callers that must not
         *  wait for it (the chain's writer thread, which the node's thread may be waiting for).  The node broadcasts
         *  the blocks and transactions handed over this way later, on its thread, in the order they were handed over;
         *  those handed over once close() has begun are dropped.  Thread-safe, but not to be called while the node
         *  is being destroyed.
         */
        void broadcast_without_waiting(const std::shared_ptr<full_block_type>& full_block);
        void broadcast_without_waiting(const std::shared_ptr<hive::chain::full_transaction_type>& full_transaction);

        /**
         *  Node starts the process of fetching all items after item_id of the
         *  given item_type.   During this process messages are not broadcast.
         */
        virtual void sync_from(const item_id& current_head_block, const std::vector<uint32_t>& hard_fork_block_numbers);

        bool is_connected() const;

        void set_advanced_node_parameters(const fc::variant_object& params);
        node_configuration get_advanced_node_parameters()const;
        message_propagation_data get_transaction_propagation_data(const hive::protocol::transaction_id_type& transaction_id);
        message_propagation_data get_block_propagation_data(const hive::protocol::block_id_type& block_id);
        node_id_t get_node_id() const;
        void set_allowed_peers(const std::vector<node_id_t>& allowed_peers);

        /**
         * Instructs the node to forget everything in its peer database, mostly for debugging
         * problems where nodes are failing to connect to the network
         */
        void clear_peer_database();

        void set_total_bandwidth_limit(uint32_t upload_bytes_per_second, uint32_t download_bytes_per_second);

        fc::variant_object network_get_info() const;
        fc::variant_object network_get_usage_stats() const;

        std::vector<potential_peer_record> get_potential_peers() const;

        fc::variant_object get_call_statistics() const;
      private:
        std::unique_ptr<detail::node_impl, detail::node_impl_deleter> my;
   };

    class simulated_network : public node
    {
    public:
      ~simulated_network();
      simulated_network(const std::string& user_agent, appbase::application& app, hive::chain::blockchain_worker_thread_pool& thread_pool) : node(user_agent, app, thread_pool) {}
      void listen_to_p2p_network(std::function<bool()> break_callback) override {}
      void connect_to_p2p_network() override {}
      void connect_to_endpoint(const fc::ip::endpoint& ep) override {}

      fc::ip::endpoint get_actual_listening_endpoint() const override { return fc::ip::endpoint(); }

      void sync_from(const item_id& current_head_block, const std::vector<uint32_t>& hard_fork_block_numbers) override {}
      void broadcast(const std::shared_ptr<full_block_type>& full_block) override;
      void broadcast(const std::shared_ptr<hive::chain::full_transaction_type>& full_transaction) override;
      void add_node_delegate(node_delegate* node_delegate_to_add);

      virtual uint32_t get_connection_count() const override { return 8; }
    private:
      struct node_info;
      void message_sender(node_info* destination_node);
      std::list<node_info*> network_nodes;
    };


   typedef std::shared_ptr<node> node_ptr;
   typedef std::shared_ptr<simulated_network> simulated_network_ptr;

  /**
   * Whether a hello from @p peer_node_id must be rejected as a duplicate when this node, @p my_node_id,
   * already holds another connection to the node with the hello's key.  Which node it is the key tells;
   * the ids only order the two ends, as released nodes order them.
   *
   * Of two nodes that open several connections to each other at once (a dual-stack seed dialed on
   * both address families, or both nodes dialing each other), only the one with the lower node id
   * rejects duplicates, keeping whichever connection's hello reached it first.  The other node
   * accepts every hello from it and lets those rejections close the extra connections, so both
   * nodes keep the same connection and at least one always survives.
   */
  bool rejects_duplicate_hello(const node_id_t& my_node_id, const node_id_t& peer_node_id);

  /**
   * Whether a connection_rejected_message with @p reason_code means the rejecting peer failed us.
   * already_connected and connected_to_self do not: the peer is up and answered, the connection
   * was merely redundant.
   */
  bool rejection_is_failure(rejection_reason_code reason_code);

  /**
   * Whether a peer whose newest block is @p peers_head_block_num needs blocks older than our tail
   * block @p our_tail_block_num (1 unless we prune our block log), so that we can't help it sync.
   * A peer lagging behind our tail by at most GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS blocks is still
   * served: it catches up through normal block propagation.
   */
  bool peer_needs_blocks_we_pruned(uint32_t peers_head_block_num, uint32_t our_tail_block_num);

  /**
   * Circuit breaker for punitive disconnects: once @p count disconnects have been recorded within
   * the last @p window, further ones are refused until the oldest recorded one leaves the window.
   */
  class disconnect_breaker
  {
  public:
    disconnect_breaker(uint32_t count, fc::microseconds window);

    /// Whether a disconnect at @p now must be refused.  When it is not, it is recorded against the window.
    bool tripped(fc::time_point now);

  private:
    const uint32_t _count;
    const fc::microseconds _window;
    std::deque<fc::time_point> _recent_disconnect_times;
  };

  /**
   * The strikes a peer holds for answering item_not_available (or item_busy_message without deferring its replies)
   * for items it advertised and we asked it for, once another peer delivered the item (see unavailable_answers).  A block copy that is late or slow is no strike: it only lowers the
   * peer's block-fetching priority (see peer_connection::is_block_fetching_deprioritized()), and a request the peer
   * never answers ends the connection at its timeout (see requested_items::timed_out()).  Answers within
   * GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC of the last one that counted are no new strike, each strike is forgotten GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC
   * after it was made, and any requested delivery that passed validation (a transaction the chain accepted, or a block
   * pushed onto the chain we follow) clears them all.
   * At GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES the peer is disconnected.
   */
  class unavailable_item_strikes
  {
  public:
    /// Records an answer at @p now; returns whether it was a new strike
    bool record(fc::time_point now);
    /// the peer delivered an item we asked it for at @p now
    void clear(fc::time_point now);
    /// when clear() was last called: an answer given before then is no strike, the delivery came after it
    fc::time_point last_cleared() const { return _last_cleared; }
    /// the strikes not yet forgotten at @p now
    uint32_t count(fc::time_point now) const;
    bool exhausted(fc::time_point now) const { return count(now) >= GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES; }

  private:
    /// when each strike not yet forgotten was made, oldest first; strikes are a demotion apart, so few are kept
    std::deque<fc::time_point> _strike_times;
    fc::time_point _last_cleared;
  };

  /**
   * The long fetch_blockchain_item_ids synopses (more than GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS ids) a peer sent,
   * each forgotten GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC after it came.  The connection ends past
   * GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES, so few are kept.  All calls in time order, from one thread.
   */
  class long_synopses
  {
  public:
    /// Records one received at @p now; returns how many are not yet forgotten, this one included
    uint32_t record(fc::time_point now);

  private:
    /// when each one not yet forgotten came, oldest first
    std::deque<fc::time_point> _times;
  };

  /**
   * A running average of how long a peer took to deliver the blocks we asked it for during normal operation, from when
   * the request was written to when the copy completed.  Each copy counts one part in
   * GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT, the first one all of it.  For every
   * GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC without a new copy it moves halfway towards a neutral value the caller
   * gives (the median of the connected proven peers' averages, see median_block_delivery_time()), so a peer measured
   * once is taken for a typical one in time, not for a fast one.  All calls in time order
   */
  class block_delivery_average
  {
  public:
    /// a copy completed @p delivery_time after its request, at @p now; it counts against the average at @p now
    void record(fc::microseconds delivery_time, fc::time_point now, std::optional<fc::microseconds> neutral);
    /// the average at @p now, decayed towards @p neutral (not at all without one); none while no copy was recorded
    std::optional<fc::microseconds> average(fc::time_point now, std::optional<fc::microseconds> neutral) const;
    /// the average as of the last copy, none while no copy was recorded
    std::optional<fc::microseconds> recorded() const;

  private:
    fc::microseconds _average;
    fc::time_point _updated;
  };

  /// The median of @p averages (the mean of the middle two for an even count), none for none
  std::optional<fc::microseconds> median_block_delivery_time(std::vector<fc::microseconds> averages);

  /**
   * Whether a peer whose block delivery average is @p delivery_time is a slow block source next to the fastest connected
   * proven peer that is not deprioritized, whose average is @p fastest: more than GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR
   * times it plus GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS
   */
  bool is_slow_block_source(fc::microseconds delivery_time, fc::microseconds fastest);

  /**
   * The item_not_available answers peers gave for items they advertised, waiting to be judged: one is a strike only
   * if another peer delivers the item and the chain accepts it within GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC of
   * the answer (see GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC); an answer for an item nobody delivers is forgotten
   * then.  At most GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS are kept, the oldest forgotten first.  All calls in
   * time order, from one thread.
   */
  class unavailable_answers
  {
  public:
    struct answer
    {
      node_id_t peer;
      fc::time_point answered;
    };

    /// @p peer answered item_not_available for @p item at @p now
    void record(const item_id& item, const node_id_t& peer, fc::time_point now);
    /// @p item was delivered and accepted at @p now: removes and returns the answers given for it that are not yet
    /// forgotten, oldest first
    std::vector<answer> take(const item_id& item, fc::time_point now);
    size_t size() const { return _answers.size(); }

  private:
    void expire(fc::time_point now);

    struct entry
    {
      item_id item;
      answer given;
    };
    struct by_item{};
    struct by_age{};
    typedef boost::multi_index_container<
      entry,
      boost::multi_index::indexed_by<
        boost::multi_index::sequenced<boost::multi_index::tag<by_age>>,
        boost::multi_index::hashed_non_unique<boost::multi_index::tag<by_item>,
                                              boost::multi_index::member<entry, item_id, &entry::item>,
                                              p2p_item_hash>>> entry_set_type;
    entry_set_type _answers;
  };

  /**
   * How long a peer kept transactions we asked it for and then answered busy for them (item_busy_message), within
   * consecutive windows of GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC.  It is busy from the earliest request it answered
   * busy for (time already counted aside) until it delivers a transaction again, so a peer that holds requests and only
   * then answers busy is busy all the while, whether it delivers one of them before its busy answers or after.  A peer busy for more than half a window is demoted for
   * transactions (node_impl::on_item_busy_message()): busy answers can't hold our requests, and the fetch gate's
   * headroom, for most of the time with no strike or demotion.  All calls in time order, from one thread.
   */
  class transaction_busy_time
  {
  public:
    /// The peer answered busy at @p now for a transaction we asked it for at @p requested
    void record_busy(fc::time_point requested, fc::time_point now);
    /// The peer delivered a transaction we asked it for at @p now
    void record_delivery(fc::time_point now);
    /// whether the peer was busy for more than half of the window that holds @p now, so far
    bool mostly_busy(fc::time_point now);

  private:
    void advance_window(fc::time_point now);

    fc::time_point _window_start;
    fc::microseconds _busy_in_window;
    /// since when the peer has been busy, while it is
    std::optional<fc::time_point> _busy_since;
    /// the end of the last busy spell counted
    fc::time_point _counted_until;
  };

  /**
   * Wakes a loop that is triggered by events, letting the triggers that arrive within a minimum interval
   * of the start of its last iteration share one later iteration.  An urgent trigger never waits.
   * All calls must come from the loop's thread.
   */
  class coalescing_loop_trigger
  {
  public:
    /// Marks the start of an iteration: it handles every trigger made before this call
    void begin_iteration();

    void trigger(bool urgent);

    /**
     * Returns when the next iteration is due: at once after an urgent trigger, otherwise for a trigger once
     * @p minimum_interval has passed since begin_iteration(), and in any case at @p wake_at (fc::time_point::maximum()
     * for none).  A zero @p minimum_interval makes every trigger run the next iteration at once.
     */
    void wait(fc::microseconds minimum_interval, fc::time_point wake_at);

  private:
    fc::time_point _iteration_start;
    bool _triggered = false;
    bool _urgent = false;
    fc::promise<void>::ptr _wake_promise;
  };

  /**
   * Hands results produced on other threads to one consumer, in the order they were pushed.  The first push
   * after the consumer last took the results calls the scheduling function given at construction, so results
   * that arrive before the consumer gets to them share one take.  Once closed, pushes are discarded and the
   * scheduling function is not called any more.  Thread-safe.
   */
  template<typename Completion>
  class completion_queue
  {
  public:
    /// @p schedule_take must arrange for take_all() to be called; it is called with the queue's lock held
    explicit completion_queue(std::function<void()> schedule_take) : _schedule_take(std::move(schedule_take)) {}

    void push(Completion completion)
    {
      std::lock_guard<std::mutex> guard(_mutex);
      if (_closed)
        return;
      _completions.push_back(std::move(completion));
      if (!_take_scheduled)
      {
        _take_scheduled = true;
        _schedule_take();
      }
    }

    /// Every result pushed since the last call, oldest first
    std::deque<Completion> take_all()
    {
      std::lock_guard<std::mutex> guard(_mutex);
      _take_scheduled = false;
      return std::exchange(_completions, {});
    }

    /// Discards the results not taken yet and every later push.  Once it returns, the scheduling function is not called again.
    void close()
    {
      std::lock_guard<std::mutex> guard(_mutex);
      _closed = true;
      _completions.clear();
    }

    bool is_closed() const
    {
      std::lock_guard<std::mutex> guard(_mutex);
      return _closed;
    }

  private:
    const std::function<void()> _schedule_take;
    mutable std::mutex _mutex;
    std::deque<Completion> _completions;
    bool _take_scheduled = false;
    bool _closed = false;
  };

  /**
   * Counts the items handed over for processing whose results have not been applied yet, and makes the tasks
   * that would hand over more wait while the count is at the limit.  All calls must come from one thread.
   */
  class in_flight_limit
  {
  public:
    /**
     * Waits, letting other tasks run, until fewer than @p limit items are in flight (0 for no limit), then counts one more.
     * @throws fc::canceled_exception once closed
     */
    void acquire(uint32_t limit);

    /// Counts @p count items fewer in flight
    void release(uint32_t count);

    /// Wakes the waiting tasks; acquire() throws from now on
    void close();

    uint32_t in_flight() const { return _in_flight; }

  private:
    void wake_waiters();

    uint32_t _in_flight = 0;
    bool _closed = false;
    fc::promise<void>::ptr _released;
  };

  /// What fetch_candidate_queue::take_next() does with the entry it looks at
  enum class fetch_candidate_verdict
  {
    take, ///< request the item from the peer now
    drop, ///< the item can't or needn't be requested from the peer any more
    keep  ///< not now: look at the entry again in the next pass
  };

  /// The end of its lane fetch_candidate_queue::take_next() takes transactions from
  enum class fetch_candidate_order
  {
    oldest_first,
    /// for the transaction fetch gate's minimum (GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH): the newest ids are
    /// the likeliest to be fast-confirms, which their witnesses broadcast as soon as the block arrives
    newest_first
  };

  /**
   * The items one peer advertised to us that we want to fetch, so that choosing what to request from the peer
   * looks at nothing else.  Blocks come before transactions, each lane in the order the items were added.
   * Entries are judged only when reached, so an entry for an item that is no longer wanted costs one look;
   * entries older than the fetch window are trimmed whenever one is added, which bounds the queue by what the
   * peer advertised within the window, and when trim() is called.
   */
  class fetch_candidate_queue
  {
  public:
    /// Adds @p item, queued (again) at @p now; entries queued before @p oldest_to_keep are discarded
    void push(const item_id& item, fc::time_point now, fc::time_point oldest_to_keep);

    /// Discards the entries queued before @p oldest_to_keep
    void trim(fc::time_point oldest_to_keep);

    /// Starts a pass: entries kept in the previous one are looked at again
    void begin_pass();

    /**
     * Within a pass, the next entry @p judge (called as `fetch_candidate_verdict(const item_id&)`) says to take,
     * looking at transactions only if @p include_transactions, from the end of their lane @p order says; none once
     * the pass has looked at every entry.  Taken and dropped entries are removed, kept ones stay for the next pass.
     * @p examined counts every entry looked at.
     */
    template<typename Judge>
    std::optional<item_id> take_next(bool include_transactions, fetch_candidate_order order, Judge&& judge, uint64_t& examined)
    {
      if (std::optional<item_id> item = take_oldest_from(_blocks, _blocks_kept, 0, judge, examined))
        return item;
      if (!include_transactions)
        return std::nullopt;
      if (order == fetch_candidate_order::newest_first)
        return take_newest_from(_transactions, _transactions_kept, _transactions_newest_kept, judge, examined);
      return take_oldest_from(_transactions, _transactions_kept, _transactions_newest_kept, judge, examined);
    }

    template<typename Judge>
    std::optional<item_id> take_next(bool include_transactions, Judge&& judge, uint64_t& examined)
    {
      return take_next(include_transactions, fetch_candidate_order::oldest_first, judge, examined);
    }

    /**
     * Whether a transaction entry not yet looked at in this pass is one @p wanted (called as
     * `bool(const item_id&)`) says would be taken; the entries before it that are not wanted are dropped, as
     * take_next() would drop them.  @p examined counts every entry looked at.
     */
    template<typename Wanted>
    bool has_transaction_to_take(Wanted&& wanted, uint64_t& examined)
    {
      while (_transactions_kept + _transactions_newest_kept < _transactions.size())
      {
        ++examined;
        if (wanted(_transactions[_transactions_kept].item))
          return true;
        _transactions.erase(_transactions.begin() + _transactions_kept);
      }
      return false;
    }

    bool has_blocks() const { return !_blocks.empty(); }
    /// whether block @p item is among the entries; looks through the blocks, which are few
    bool has_block(const item_id& item) const;
    bool has_transactions() const { return !_transactions.empty(); }
    size_t size() const { return _blocks.size() + _transactions.size(); }
    void clear();

  private:
    struct entry
    {
      item_id item;
      fc::time_point queued;
    };

    // entries kept in this pass are the first `kept` and the last `newest_kept` ones of their lane
    template<typename Judge>
    static std::optional<item_id> take_oldest_from(std::deque<entry>& lane, size_t& kept, size_t newest_kept, Judge& judge,
                                                   uint64_t& examined)
    {
      while (kept + newest_kept < lane.size())
      {
        ++examined;
        const item_id item = lane[kept].item;
        switch (judge(item))
        {
        case fetch_candidate_verdict::take:
          lane.erase(lane.begin() + kept);
          return item;
        case fetch_candidate_verdict::drop:
          lane.erase(lane.begin() + kept);
          break;
        case fetch_candidate_verdict::keep:
          ++kept;
          break;
        }
      }
      return std::nullopt;
    }

    template<typename Judge>
    static std::optional<item_id> take_newest_from(std::deque<entry>& lane, size_t kept, size_t& newest_kept, Judge& judge,
                                                   uint64_t& examined)
    {
      while (kept + newest_kept < lane.size())
      {
        ++examined;
        const auto position = lane.end() - 1 - newest_kept;
        const item_id item = position->item;
        switch (judge(item))
        {
        case fetch_candidate_verdict::take:
          lane.erase(position);
          return item;
        case fetch_candidate_verdict::drop:
          lane.erase(position);
          break;
        case fetch_candidate_verdict::keep:
          ++newest_kept;
          break;
        }
      }
      return std::nullopt;
    }

    std::deque<entry> _blocks;
    std::deque<entry> _transactions;
    size_t _blocks_kept = 0;
    size_t _transactions_kept = 0;
    size_t _transactions_newest_kept = 0;
  };

  /**
   * The order in which the peers of a fetch pass take their turns, one item each, round after round until none
   * takes one.  The peers are listed in connection order, which stays the same from pass to pass, and the turns
   * start with the first listed peer after the one that took the last transaction of an earlier pass, wrapping
   * round.  So when the headroom (transaction_fetch_gate) is worth only a few transactions per pass it reaches
   * every peer with candidates over successive passes, instead of always the first ones in connection order.
   * Each round goes by rank first (see take_turns()), so the peers whose deliveries the chain accepted are not
   * outnumbered by others that only advertise.  Peers are identified by address only; a peer that disconnected is
   * never visited, and the turns then start with the first listed peer.
   */
  class fetch_turn_order
  {
  public:
    /// Called for every connected peer in connection order, before it is listed for the pass or not, with how many
    /// peers were listed before it
    void visit(const void* peer, size_t listed_before)
    {
      // the first listed peer after the taker is the one at the number of peers listed by the time the next peer
      // is visited (or the listing ends), whether the taker itself was listed or not
      if (_after_taker)
        _first_turn = listed_before;
      _after_taker = peer == _last_transaction_taker;
    }

    /**
     * Runs the turns of the @p listed peers: @p take_turn (called as `bool(size_t)` with the index of a listed
     * peer) lets that peer take one item and returns whether it took one.  In each round the peers of a higher
     * @p rank (called once per listed peer as `uint64_t(size_t)`) take their turns before those of a lower one, and
     * peers of one rank in the rotation described above.  Ends the pass's listing.
     */
    template<typename Rank, typename TakeTurn>
    void take_turns(size_t listed, Rank&& rank, TakeTurn&& take_turn)
    {
      if (_after_taker)
        _first_turn = listed;
      const size_t first = listed > 0 ? _first_turn % listed : 0;
      _first_turn = 0;
      _after_taker = false;
      std::vector<uint64_t> ranks(listed);
      std::vector<size_t> turns(listed);
      for (size_t turn = 0; turn < listed; ++turn)
      {
        ranks[turn] = rank(turn);
        turns[turn] = (first + turn) % listed;
      }
      std::stable_sort(turns.begin(), turns.end(), [&](size_t a, size_t b) { return ranks[a] > ranks[b]; });
      for (bool item_taken = true; item_taken;)
      {
        item_taken = false;
        for (size_t turn : turns)
          item_taken |= take_turn(turn);
      }
    }

    /// Records that @p peer took a transaction; the last one recorded decides where the next pass starts
    void record_transaction(const void* peer) { _last_transaction_taker = peer; }

  private:
    const void* _last_transaction_taker = nullptr;
    size_t _first_turn = 0;
    bool _after_taker = false;
  };

  /**
   * A peer's recent mean transaction size, from the transactions it sent us that the chain accepted, and how many
   * transactions one request may ask it for so the expected reply stays within GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH.
   * Until the peer sends a transaction its mean is taken to be GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE, a
   * starting guess, so a first request can bring back more than that limit if the peer's transactions are larger.
   * A transaction larger than the mean moves it a quarter of the way, a smaller one a sixteenth, so a burst of
   * large transactions shrinks the next request quickly and requests grow back over a few round trips.
   */
  class transaction_size_estimate
  {
  public:
    transaction_size_estimate();

    /// Records a transaction of @p transaction_size bytes, counted as at most @p largest_transaction_size (the largest
    /// the chain accepts), so the mean never exceeds it
    void record(size_t transaction_size, size_t largest_transaction_size = std::numeric_limits<size_t>::max());
    size_t mean() const { return _mean; }
    /// whether record() was called: until then mean() is only the initial assumption
    bool recorded() const { return _recorded; }
    /// whether the peer queues our replies only as its send queue drains (GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES);
    /// false until set
    void set_peer_defers_replies(bool defers) { _peer_defers_replies = defers; }
    bool peer_defers_replies() const { return _peer_defers_replies; }
    /// at least 1, at most GRAPHENE_NET_MAX_TRANSACTIONS_PER_PEER_DURING_NORMAL_OPERATION
    size_t max_transactions_per_request() const;
    /**
     * How many more transactions the peer may be asked for while @p in_flight are outstanding with it, in requests
     * of at most max_transactions_per_request() each: as many as keeps the outstanding ones within
     * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER and their expected bytes within
     * GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER, though always one full request; within one full request
     * unless the peer defers its replies (see set_peer_defers_replies()).  While some are
     * outstanding it is 0 until there is room for half a request, so a peer kept busy is asked in batches rather
     * than a few transactions at a time.
     */
    size_t transactions_to_request(size_t in_flight) const;

  private:
    size_t _mean;
    bool _recorded = false;
    bool _peer_defers_replies = false;
  };

  /**
   * The items requested from one peer during normal operation that it has not sent or refused yet, each with the
   * time it was requested.  Counts the transactions among them, so the fetch loop sees at once how much of the
   * peer's transaction window is taken and whether a block is outstanding, and keeps when the peer last delivered
   * a transaction we asked for, which is what an outstanding transaction's timeout is measured from (see timed_out()).
   * A block request also has a deadline (see block_request_deadline()), which runs from the time the request was
   * written to the peer's socket (see record_block_requests_written()).
   */
  class requested_items
  {
  public:
    using map_type = std::unordered_map<item_id, fc::time_point, p2p_item_hash>;
    using const_iterator = map_type::const_iterator;

    /// @p block_deadline is that of a block request, measured from @p requested
    void insert(const item_id& item, fc::time_point requested, fc::microseconds block_deadline = fc::microseconds());
    void erase(const_iterator iter);
    void clear();
    /// the deadline @p item, a block requested and not yet erased, was requested with
    fc::microseconds block_deadline(const item_id& item) const;
    /// the requests for blocks requested at or before @p queued, a request for them queued then, were written to the
    /// peer's socket at @p written; those already written keep their time
    void record_block_requests_written(fc::time_point queued, fc::time_point written);
    /**
     * When the request for @p item, a block requested and not yet erased, was written to the peer's socket; none while
     * it waits in our own send queue (or is not requested).  A block request's deadline runs from then, so the time
     * the request waited in our send queue doesn't count against the peer
     */
    std::optional<fc::time_point> block_request_sent(const item_id& item) const;
    /**
     * The block requested first among those whose request was written to the peer's socket and not yet erased (the
     * first of a request for several, as they were inserted), if any: the one a block message arriving from the peer
     * answers, as the peer answers our requests in order
     */
    std::optional<item_id> oldest_written_block_request() const;
    const_iterator find(const item_id& item) const { return _items.find(item); }
    const_iterator begin() const { return _items.begin(); }
    const_iterator end() const { return _items.end(); }
    bool empty() const { return _items.empty(); }
    size_t size() const { return _items.size(); }
    size_t transactions() const { return _transactions; }
    size_t blocks() const { return _items.size() - _transactions; }

    /// the peer delivered a transaction we asked it for; saying it doesn't have one is no progress
    void record_transaction_delivery(fc::time_point when) { _last_transaction_delivery = when; }
    /**
     * One of the items the peer has kept us waiting for longer than @p timeout at @p now, if any.  A transaction
     * waits from when it was requested or the peer last delivered one (record_transaction_delivery()), whichever is
     * later, so a peer delivering a large window at link speed is not taken for one that ignores us, but no longer
     * than GRAPHENE_NET_MAX_TRANSACTION_REQUEST_TIMEOUTS_WHILE_DELIVERING timeouts from its request.  A block waits
     * from when it was requested or bytes of @p block_download, the block message arriving from the peer if one is
     * (see peer_connection::get_block_message_in_progress()), last arrived, whichever is later, but no longer than
     * GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING timeouts from its request: a large block on a slow
     * link of ours is not the peer ignoring us.  Other messages from the peer don't extend it.
     */
    std::optional<item_id> timed_out(fc::time_point now, fc::microseconds timeout,
                                     const message_in_progress* block_download = nullptr) const;

  private:
    struct block_request
    {
      fc::microseconds deadline;
      /// when the request was written to the socket; fc::time_point() until it is
      fc::time_point written;
      /// the order the blocks were requested in
      uint64_t sequence = 0;
    };
    map_type _items;
    std::unordered_map<item_id, block_request, p2p_item_hash> _block_requests;
    uint64_t _next_block_request_sequence = 0;
    size_t _transactions = 0;
    fc::time_point _last_transaction_delivery;
  };

  /**
   * What the peers are known to have of the transactions relayed within the inventory window: which peers
   * advertised each transaction to us and which we advertised it to.  One record per transaction, found with
   * one hash lookup, holds a bitmap of each kind over peer slots, so recording or checking a peer is a bit
   * operation rather than a lookup in a set of the peer's own.
   *
   * A peer holds a slot from acquire_slot() to release_slot(), which clears the slot from every record, so a
   * reused slot starts with no knowledge.  Slots are reused lowest first and a record's bitmaps are widened
   * only when a bit past their width is set, so they take one word per kind, inside the record, up to 64 peers.
   *
   * A record expires once the inventory window has passed since a peer was last recorded in it (a peer's
   * knowledge outlives its own advertisement by however much later the last other peer was recorded).
   * Records are kept in that order, so expire() looks only at the expired ones.  A record on hold() does not
   * expire until its hold ends, so a transaction the client holds for longer than the window is still not
   * advertised back to the peers that advertised it to us when it is released.  All calls from one thread.
   */
  class transaction_inventory
  {
  public:
    using slot_type = uint32_t;

    class record
    {
    public:
      explicit record(const item_hash_t& item) : item(item) {}

      bool advertised_to_us(slot_type slot) const { return test(slot, advertised_to_us_kind); }
      bool advertised_to_peer(slot_type slot) const { return test(slot, advertised_to_peer_kind); }

    private:
      friend class transaction_inventory;
      static constexpr unsigned advertised_to_us_kind = 0;
      static constexpr unsigned advertised_to_peer_kind = 1;
      static constexpr unsigned kinds = 2;

      bool test(slot_type slot, unsigned kind) const;
      /// whether the bit was clear
      bool set(slot_type slot, unsigned kind) const;
      /// whether the bit was set
      bool reset(slot_type slot, unsigned kind) const;

      item_hash_t item;
      // the records' container only indexes `item`, so the rest may change in place.
      // Word kinds * w + kind holds the bits of slots 64 * w to 64 * w + 63
      mutable boost::container::small_vector<uint64_t, kinds> bits;
      mutable fc::time_point_sec last_recorded;
      // see hold(); fc::time_point_sec() when not held
      mutable fc::time_point_sec held_until;
    };

    slot_type acquire_slot();
    void release_slot(slot_type slot);

    /// The record of @p item, or null if there is none.  Valid until the next expire() or release_slot()
    const record* find(const item_hash_t& item) const;
    /// The record of @p item, created if there is none.  Valid until the next expire() or release_slot()
    const record& get(const item_hash_t& item, fc::time_point_sec now);

    bool advertised_to_us(slot_type slot, const item_hash_t& item) const;
    /// Returns whether the peer in @p slot had not advertised @p item to us yet
    bool record_advertised_to_us(slot_type slot, const item_hash_t& item, fc::time_point_sec now);
    /// The peer in @p slot doesn't have @p item after all
    void forget_advertised_to_us(slot_type slot, const item_hash_t& item);
    /// Returns whether we had not advertised @p item_record to the peer in @p slot yet
    bool record_advertised_to_peer(const record& item_record, slot_type slot, fc::time_point_sec now);
    /// Keeps the record of @p item, if there is one, as if a peer had been recorded in it at @p now: while a peer
    /// we asked for it may still deliver it, the record must still say who else advertised it
    void keep(const item_hash_t& item, fc::time_point_sec now);
    /// We received and validated @p item: every peer that advertised it to us counts as having been
    /// advertised it instead, so it no longer counts against the peer's limit of advertisements to us
    /// but we still don't advertise it back
    void mark_received(const item_hash_t& item);
    /// Keeps the record of @p item, if there is one, from expiring until end_hold() or cancel_hold() or, at the latest,
    /// until the window has passed since @p expiration (when the transaction expires) or since
    /// GRAPHENE_NET_MAX_TRANSACTION_HOLD_SEC after @p now, whichever is earlier, so the record of one that is never
    /// released goes too
    void hold(const item_hash_t& item, fc::time_point_sec expiration, fc::time_point_sec now);
    /// Ends the hold on the record of @p item, if there is one, keeping it as if a peer had been recorded in it at
    /// @p now, so it still says who advertised it to us when its transaction is advertised
    void end_hold(const item_hash_t& item, fc::time_point_sec now);
    /// Ends the hold on the record of @p item, if there is one, whose transaction will not be advertised: the record
    /// expires a window after a peer was last recorded in it, as if it had never been held
    void cancel_hold(const item_hash_t& item);
    /// We have @p item and the peer in @p slot has it too: we don't advertise it to them, and it doesn't count against
    /// their limit of advertisements to us.  Only an existing record is marked, and it is not made newer
    void mark_peer_has(slot_type slot, const item_hash_t& item);

    /// Forgets the records nobody was recorded in since before @p oldest_to_keep
    void expire(fc::time_point_sec oldest_to_keep);

    uint32_t advertised_to_us_count(slot_type slot) const;
    uint32_t advertised_to_peer_count(slot_type slot) const;
    size_t size() const { return _records.size(); }
    /// how many records are held (hold() without end_hold() or cancel_hold() yet), expired holds included until expire()
    size_t held_count() const { return _held_count; }

  private:
    struct slot_state
    {
      bool in_use = false;
      std::array<uint32_t, record::kinds> counts{};
    };
    struct by_item{};
    struct by_last_recorded{};
    typedef boost::multi_index_container<
      record,
      boost::multi_index::indexed_by<
        boost::multi_index::hashed_unique<boost::multi_index::tag<by_item>,
                                          boost::multi_index::member<record, item_hash_t, &record::item>,
                                          p2p_item_hash>,
        boost::multi_index::sequenced<boost::multi_index::tag<by_last_recorded>>>> record_set_type;

    void set_bit(const record& item_record, slot_type slot, unsigned kind);
    bool set_bit_and_record_time(const record& item_record, slot_type slot, unsigned kind, fc::time_point_sec now);
    void record_time(const record& item_record, fc::time_point_sec now);
    void reset_bit(const record& item_record, slot_type slot, unsigned kind);
    void cancel_hold(const record& item_record);

    record_set_type _records;
    std::vector<slot_state> _slots;
    size_t _held_count = 0;
  };

  /**
   * What the node's p2p work cost and how it was batched since the last report, for the periodic
   * GRAPHENE_NET_STATISTICS_LOGGER report.  Counting is plain arithmetic, cheap enough to do whether or not
   * the report is written.  All calls must come from one thread.
   */
  class p2p_statistics
  {
  public:
    /// fetch_items_loop()
    struct fetch_scheduling
    {
      uint64_t wakes = 0;
      uint64_t candidates_examined = 0;
      uint64_t items_requested = 0;
      uint64_t items_expired = 0;
      uint64_t transactions_gated = 0; ///< wakes in which the gate (transaction_fetch_gate::held_back()) kept transactions from being requested
      uint64_t transactions_bounded = 0; ///< wakes in which the gate's headroom (transaction_fetch_gate::bounded()) kept transactions from being requested
      fc::microseconds gated_time; ///< how long the gate was closed (transaction_fetch_gate::closed()), see record_gate()
      fc::microseconds scheduling_time;
    };

    /// completion latency bucket upper bounds in microseconds; the last bucket has none
    static constexpr std::array<int64_t, 6> completion_latency_bounds_us{100, 250, 500, 1000, 2000, 5000};

    /// transactions received from peers and handed to the client for validation
    struct transaction_handoff
    {
      uint64_t submissions = 0;
      uint64_t completions = 0;
      uint32_t max_in_flight = 0;
      uint64_t in_flight_sum = 0; ///< in flight after each submission, for the mean
      std::array<uint64_t, completion_latency_bounds_us.size() + 1> completion_latency{}; ///< submit -> client result
      uint64_t limit_waits = 0;   ///< times the transactions in flight reached maximum_transactions_in_flight, so fetching stopped
      fc::microseconds limit_wait_time; ///< how long fetching stayed stopped so, all those times together
      uint64_t not_relayed = 0;   ///< transactions the client accepted but said not to relay (transaction_validated_callback)
      uint64_t released = 0;      ///< transactions the client later released for relaying (transaction_release_callback)
    };

    /// peer_connection socket writes
    struct send_batching
    {
      uint64_t writes = 0;
      uint64_t messages = 0;
      uint64_t bytes = 0;
    };

    /// fetch_items_message requests for transactions
    struct request_sizing
    {
      uint64_t transaction_requests = 0;
      uint64_t transactions_requested = 0;
      uint64_t byte_cap_bound = 0; ///< requests cut short by GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH
    };

    /// answers and copies that may count as withholding an advertised item (see unavailable_item_strikes)
    struct withholding_counts
    {
      uint64_t not_available_answers = 0; ///< item_not_available for items the peer advertised and we asked it for
      uint64_t busy_answers = 0;          ///< item_busy_message for transactions we asked for: no strike
      uint64_t strikes = 0;
      uint64_t disconnects = 0;           ///< peers disconnected for reaching GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES
    };

    /// how block copies we asked for during normal operation arrived
    struct block_fetching_counts
    {
      uint64_t late_block_copies = 0; ///< copies that completed past their request's deadline, see node_impl::record_late_block_copy()
    };

    fetch_scheduling fetch;
    withholding_counts withholding;
    block_fetching_counts block_fetching;

    /// @p in_flight counts the submitted transaction
    void record_submission(uint32_t in_flight);
    void record_limit_wait(fc::microseconds waited);
    void record_completion(fc::microseconds latency);
    void record_not_relayed();
    void record_released(size_t transactions);
    /// Records whether the transaction fetch gate of the pass that began at @p now was closed; the time from a pass
    /// whose gate was closed until the next pass (or report) counts towards fetch_scheduling::gated_time
    void record_gate(bool closed, fc::time_point now);
    void record_write(size_t messages, size_t bytes);
    /// @p max_transactions is the most the request could ask for: the per-peer limit, or less when the byte cap is lower
    void record_transaction_request(size_t transactions, size_t max_transactions);

    const transaction_handoff& handoff() const { return _handoff; }
    const send_batching& sending() const { return _sending; }
    const request_sizing& requests() const { return _requests; }

    /**
     * Everything recorded since the last report (or since construction), as of @p now, with @p in_flight
     * transactions in flight now, @p items_queued items waiting to be fetched and the pending pool at @p pool;
     * counting starts over.  @p transactions_requested_per_peer holds, for each active peer, the transactions
     * requested from it in the period (the caller resets those counts); the report gives their spread.
     */
    fc::variant_object take_report(fc::time_point now, uint32_t in_flight, size_t items_queued,
                                   const pending_transaction_pool_size& pool,
                                   std::vector<uint64_t> transactions_requested_per_peer);

  private:
    fc::time_point _period_start = fc::time_point::now();
    std::optional<fc::time_point> _gate_closed_since;
    transaction_handoff _handoff;
    send_batching _sending;
    request_sizing _requests;
  };

  /// Whether the transaction with @p message_hash is a relay sample: one in @p one_in, the same ones on every node
  bool is_relay_sample(const message_hash_type& message_hash, uint32_t one_in = GRAPHENE_NET_RELAY_SAMPLE_ONE_IN);

  /**
   * Microseconds since the epoch on the real-time clock, read with the raw clock_gettime system call so that a
   * library intercepting the call (libfaketime gives each test node its own offset) cannot shift it
   */
  int64_t raw_realtime_microseconds();

  /// A peer that advertised a block we want to fetch
  struct block_source_candidate
  {
    bool deprioritized = false;    ///< peer_connection::is_block_fetching_deprioritized()
    bool can_take_request = false; ///< we may send the peer another request now
    bool idle = false;             ///< peer_connection::idle_block_source()
    bool delivered = false;        ///< peer_connection::delivered_block
    /// the peer's running average block delivery time (peer_connection::block_delivery_time), none while unmeasured
    std::optional<fc::microseconds> delivery_time;
    bool slow = false;             ///< is_slow_block_source() for delivery_time
  };

  /**
   * Which of @p candidates, every peer that advertised a block, to request the block from now; none means wait.
   * Candidates come in the order we would rather ask them (least loaded first).  A deprioritized peer is
   * asked only when no other peer advertised the block: while one did but cannot take a request yet, the
   * block waits for it.  Among the others that can take a request, a peer that delivered us a block before is asked
   * first: one that never did may advertise blocks only to be asked for them and withhold them.  Then an idle one is
   * asked before a busy one, whose replies to our transaction requests the peer would send ahead of the block; a peer
   * that doesn't advertise transactions to us counts as busy (see peer_connection::idle_block_source()).  Speed ranks
   * before idleness: of the peers alike in having delivered a block, a measured one that is not slow is asked first,
   * then an unmeasured one, then a slow one; of those alike in that, an idle one first, then the one with the lowest
   * delivery_time; the first one ranked so wins.  When every candidate is deprioritized, they are ranked the same way
   * among themselves.  The returned index is always that of a candidate that can take a request.
   */
  std::optional<size_t> choose_block_source(const std::vector<block_source_candidate>& candidates);

  /**
   * The deadline of a request for a block during normal operation when @p earlier_requests requests for it, younger
   * than the request timeout, are outstanding with other peers: GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS for the
   * first, GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS for the second, doubled for each later one, but no longer than
   * @p request_timeout (active_ignored_request_timeout).
   * Once every such request is past its deadline, measured from when it was written, the block is asked of another
   * advertiser (up to GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK requests)
   */
  fc::microseconds block_request_deadline(uint32_t earlier_requests, fc::microseconds request_timeout);

  /// What we know about an item a peer just advertised to us; the peer is recorded as having it in any case
  struct advertised_item_status
  {
    bool is_block = false;
    bool being_processed = false;    ///< a copy of it is being pushed to the client now
    bool requested = false;          ///< we requested it from a peer and are waiting for it
    bool recently_failed = false;    ///< a copy we fetched recently failed to push
    bool queued = false;             ///< it is in our list of items to fetch, not requested yet
    bool new_from_this_peer = false; ///< the peer had not advertised it to us before
  };

  /// How an advertisement described by advertised_item_status bears on fetching the item
  struct advertised_item_fetch_decision
  {
    bool queue = false;             ///< add it to our list of items to fetch
    bool refresh_timestamp = false; ///< it's queued already; this peer will keep it in its cache longer
    bool wake_fetch_loop = false;
  };

  /**
   * An item being processed, already requested or recently failed is not fetched (again).  A block that is
   * queued already wakes the fetch loop when the advertisement gives it a new source: the iteration that
   * queued it may have found no peer it could ask.  A repeated advertisement or a queued transaction does not.
   */
  advertised_item_fetch_decision decide_advertised_item_fetch(const advertised_item_status& status);

  /**
   * The connection to @p remote_endpoint that has not finished closing, or null if there is none.
   * Connections still closing or terminating count as well as active and handshaking ones: until
   * their socket is gone, a new outbound connection bound to our listening port would need the
   * same local and remote address/port pair and fail with "Cannot assign requested address".
   */
  peer_connection_ptr find_unclosed_connection_to_endpoint(const fc::ip::endpoint& remote_endpoint,
                                                           const std::unordered_set<peer_connection_ptr>& active_connections,
                                                           const std::unordered_set<peer_connection_ptr>& handshaking_connections,
                                                           const std::unordered_set<peer_connection_ptr>& closing_connections,
                                                           const std::unordered_set<peer_connection_ptr>& terminating_connections);

  /**
   * Whether the connect loop may dial the peer in @p record now, as far as its connection history
   * goes: a peer whose last connection failed, was rejected or failed handshaking waits
   * @p delay_until_retry after the last attempt.  The caller must still skip a peer it is
   * connected to (find_unclosed_connection_to_endpoint).
   */
  bool is_due_for_connection_attempt(const potential_peer_record& record, fc::microseconds delay_until_retry,
                                     fc::time_point now);

  /**
   * Whether @p connect_error, thrown by connecting a socket, means the local address/port pair is
   * still taken for that remote endpoint (EADDRNOTAVAIL): with the socket bound to our listening
   * port, our own previous connection to the same endpoint still lingers in the kernel (FIN_WAIT,
   * TIME_WAIT).  That is a condition of this host, not a failure of the remote peer.
   */
  bool is_local_endpoint_in_use_error(const fc::exception& connect_error);

  /**
   * The peers the connect loop leaves alone because dialing them failed with the address pair in use
   * (is_local_endpoint_in_use_error()).  Each of the first GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES such
   * failures in a row holds the peer for GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC, every later one for
   * GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC.  The count starts over once the peer is forgotten: a dial to it
   * connected or failed otherwise, or GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC passed after its hold ended without
   * another such failure.  All calls in time order, from one thread.
   */
  class local_endpoint_in_use_holds
  {
  public:
    /// Records a dial to @p endpoint that failed at @p now with the address pair in use; returns how long it is held
    fc::microseconds record(const fc::ip::endpoint& endpoint, fc::time_point now);
    void forget(const fc::ip::endpoint& endpoint);
    /// Whether the connect loop must leave @p endpoint alone at @p now
    bool is_held(const fc::ip::endpoint& endpoint, fc::time_point now) const;
    /// The earliest end of a hold still running at @p now, fc::time_point::maximum() for none
    fc::time_point next_release(fc::time_point now) const;
    /// Forgets the peers whose hold ended GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC or more before @p now
    void expire(fc::time_point now);

  private:
    struct hold
    {
      fc::time_point until;
      uint32_t failures = 0;
    };
    std::map<fc::ip::endpoint, hold> _holds;
  };

  /**
   * The host a connection to @p address counts against for the per-host connection limit: an IPv4
   * address (an IPv4-mapped IPv6 address counts as the IPv4 address it maps), or the
   * GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH (48) prefix of an IPv6 address, the block one customer is normally
   * given.  ::1 and link-local addresses (fe80::/10), which every machine on a link has its own of in the same
   * prefix, stay the full address.
   * fc::ip::address keeps no scope id, so the same link-local address seen on two links is one host.
   */
  fc::ip::address connection_host_of(const fc::ip::address& address);

  /**
   * Whether one more connection to @p address would exceed @p maximum_connections_per_host, given the
   * remote addresses of the connections already held (@p held_addresses, not including the new one).
   * Nothing is when @p maximum_connections_per_host is 0.  Exemptions (address_subnet, seeds) are the
   * caller's to apply.
   */
  bool exceeds_connections_per_host(const fc::ip::address& address, const std::vector<fc::ip::address>& held_addresses,
                                    uint32_t maximum_connections_per_host);

  /**
   * Whether one more handshaking inbound connection from @p address would exceed
   * @p maximum_handshaking_connections_per_host (GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST, more than 0),
   * given the remote addresses of those held (@p handshaking_addresses, not including the new one).  They are counted
   * as connection_host_of() counts them, but with an IPv6 prefix of GRAPHENE_NET_IPV6_HANDSHAKING_HOST_PREFIX_LENGTH
   * (64): each machine's own block, not the /48 the per-host limit takes for one host.
   */
  bool exceeds_handshaking_connections_per_host(const fc::ip::address& address, const std::vector<fc::ip::address>& handshaking_addresses,
                                                uint32_t maximum_handshaking_connections_per_host);

  /// An address block, e.g. 10.0.0.0/8 or 2001:db8::/32; one address is a block of its full length
  struct address_subnet
  {
    fc::ip::address network;
    uint8_t prefix_length = 0;

    /**
     * Parses "address" or "address/prefix_length".  Throws fc::exception for an unparsable address, or
     * a prefix length over the family's address length.
     */
    static address_subnet from_string(const std::string& text);

    /// An IPv4-mapped IPv6 address is matched as the IPv4 address it maps
    bool contains(const fc::ip::address& address) const;
  };

  bool is_in_any_subnet(const fc::ip::address& address, const std::vector<address_subnet>& subnets);

  /**
   * Whether a refused hello from @p refused_address comes from the host most inbound connections do:
   * counting the refused one, more than half of @p inbound_addresses (the remote addresses of the inbound
   * connections held) and it are on its host.  That is what a proxy rewriting source addresses looks like.
   */
  bool inbound_connections_share_host(const fc::ip::address& refused_address,
                                      const std::vector<fc::ip::address>& inbound_addresses);

  /// A peer the connect loop could dial now: routable, due for an attempt and not connected
  struct connection_candidate
  {
    fc::ip::endpoint endpoint;
    /// a seed or add-node target or an exempt address: dialed whatever its host holds already, outside the group limit
    bool exempt_from_host_limit = false;
  };

  /// A connection held, as the per-host and network group limits see it
  struct host_limited_connection
  {
    fc::ip::address address;
    /// a seed or add-node target or an exempt address: counts against its host, but is never over the limit, and is
    /// outside the network group limits
    bool exempt = false;
    bool outbound = false; ///< we dialed it
  };

  struct connection_selection_limits
  {
    uint32_t free_slots = 0;                      ///< how many connections to start at most
    uint32_t desired_connections = 0;             ///< the reserved family share is a percentage of these
    uint32_t maximum_connections_per_host = 0;    ///< 0 for no limit
    uint32_t reserved_address_family_percent = 0; ///< capped at 50
    /// outbound connections to one network group while other groups have candidates (see select_connection_candidates); 0 for no limit
    uint32_t outbound_connections_per_group = 0;
    /// the per-host limit is the default one, not set by the operator: slots no candidate under it can fill go to the others
    bool relax_connections_per_host = false;
  };

  /**
   * Which of @p candidates (in peer database order) to dial, in dialing order.  @p held are the connections held
   * already, active and handshaking.
   *
   * No candidate is picked whose host would then exceed the per-host limit (exceeds_connections_per_host),
   * unless it is exempt; an exempt connection still counts against its host's limit for the others.  Each
   * family is first given candidates until it holds its reserved share of the desired connections in outbound
   * connections, or runs out of candidates; the remaining slots go to the candidates of either family in database
   * order.  So with candidates of both families, neither is shut out by the other filling the slots first, and
   * neither is preferred past its share.  With outbound_connections_per_group, no candidate is picked whose network
   * group (connection_network_group_of) would then hold more outbound connections than that while a candidate of
   * a group holding fewer can be picked: once none can, each group holding the fewest gets one more, and so on.
   * Exempt candidates, loopback addresses and exempt held connections are outside that rule.  With
   * relax_connections_per_host, the
   * slots still free after that go to the candidates the per-host limit left out, one step at a time: at step
   * limit + 1, then limit + 2, ..., each host holding fewer than the step gets one more connection, the host then
   * holding the fewest first (the first in database order among equals).  The steps stop at
   * get_relaxed_connections_per_host() of the hosts' connections held plus candidates.  Only the first
   * GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS candidates left out take part in the steps.
   */
  std::vector<fc::ip::endpoint> select_connection_candidates(const std::vector<connection_candidate>& candidates,
                                                             const std::vector<host_limited_connection>& held,
                                                             const connection_selection_limits& limits);

  /**
   * How many connections a host may hold while the default per-host limit is relaxed.  @p available_per_host holds,
   * for each host, how many connections it could take (held plus candidates).  That is the lowest step, from
   * @p maximum_connections_per_host up, at which the hosts together reach @p desired_connections; when no step
   * does, each host's share of them, ceil(@p desired_connections / hosts), so that the host with the most candidates
   * does not take them all while the slots stay short anyway.  Never below @p maximum_connections_per_host; 0 when it
   * is 0 (no limit).
   */
  uint32_t get_relaxed_connections_per_host(const std::vector<uint32_t>& available_per_host, uint32_t maximum_connections_per_host,
                                            uint32_t desired_connections);

  /**
   * Whether a hello from a peer at @p address that dialed us is accepted over the default per-host limit while it is
   * relaxed.  @p accepted_addresses are the remote addresses of the connections whose hello we accepted.  Only while
   * they are fewer than @p desired_connections, and only while the peer's host, counting the hello, holds no more
   * than its share of them, ceil(@p desired_connections / hosts with accepted connections, the hello's included),
   * nor more than half of them.  So a node behind a NAT or on a shared /48 can reach us with more than the limit,
   * but one host dialing a restarted node first doesn't fill its slots.  While a peer expansion runs, the caller
   * passes its target as @p desired_connections.
   */
  bool accepts_inbound_hello_over_host_limit(const fc::ip::address& address, const std::vector<fc::ip::address>& accepted_addresses,
                                             uint32_t desired_connections);

  /**
   * Whether @p endpoint, which a peer at @p relayed_from gave us, is one we take: from an address message, as the
   * endpoint its hello says it listens at, as the endpoint of a firewall check, or (with @p relayed_from its own
   * address) as a record of peers.json.  IPv4-mapped forms of both are judged as the IPv4 address they map.  Never
   * port 0, an unspecified, multicast, 0.0.0.0/8, 100.64.0.0/10 or 240.0.0.0/4 address, an IPv4-compatible one
   * (::a.b.c.d), nor a NAT64 (64:ff9b::/96, 64:ff9b:1::/48), 6to4 (2002::/16), Teredo (2001::/32) or ISATAP address
   * whose embedded IPv4 address is loopback, private or one of those.  A loopback address only from a peer at a
   * loopback or the unspecified address (0.0.0.0 or ::, which dialing reaches this machine at), a private or
   * link-local one only from a peer at a private or link-local address: such an address names a machine on the
   * relaying peer's own network, and from a peer elsewhere it would only have us dial into ours.  Any other address
   * is taken.
   */
  bool accepts_exchanged_address(const fc::ip::endpoint& endpoint, const fc::ip::address& relayed_from);

  /// How a set of connections spreads over hosts (connection_host_of) and address families
  struct connection_spread
  {
    uint32_t hosts = 0;
    uint32_t ipv4 = 0;
    uint32_t ipv6 = 0;
  };

  connection_spread get_connection_spread(const std::vector<fc::ip::address>& addresses);

  /**
   * Which of @p connections (its index) to close so that a connection to a host under the per-host limit can take its
   * slot, or none: a connection that is not exempt, on a host holding more than @p maximum_connections_per_host
   * connections, the one with the most; the last such one of that host in @p connections.  None when
   * @p maximum_connections_per_host is 0.
   */
  fc::optional<size_t> select_connection_over_host_limit(const std::vector<host_limited_connection>& connections,
                                                         uint32_t maximum_connections_per_host);

  /// What the silent-peer sweep knows about one active peer
  struct silent_peer_candidate
  {
    /// when the peer last gave us what the sweep counts (an exchange of items, a delivered block); earlier the longer idle
    fc::time_point last_useful_data_time;
    bool exempt = false; ///< never picked
  };

  /// The node-wide state the silent-peer sweep judges peers in
  struct silent_peer_sweep
  {
    fc::time_point now;
    fc::microseconds window;  ///< how long a peer may give nothing; 0 picks nobody
    size_t kept_at_least = 0; ///< active connections, idle or not, left after the sweep at least
  };

  /**
   * Which of @p peers (their indices) to disconnect as idle, the longest idle first.  A peer is idle when it is not
   * exempt and gave us nothing for longer than the window, and no more are picked than leave sweep.kept_at_least of
   * all @p peers.  The silent-peer sweep of a node in sync passes the later of peer_connection::last_item_exchange_time
   * and the time our head became current as last_useful_data_time, and exempts the peers the operator configured;
   * ending a peer expansion passes the last block each peer delivered (none for a peer that delivered none), and
   * exempts the peers it doesn't close: when peers it dialed delivered, those that connected during it, peers we wait
   * for sync blocks from or that sync from us, peers that advertised a block pushed during it and the peers the
   * operator configured; otherwise every peer but those it dialed.
   */
  std::vector<size_t> select_silent_peers_to_disconnect(const std::vector<silent_peer_candidate>& peers,
                                                        const silent_peer_sweep& sweep);

  /// What the inactive connections check does with a connection still handshaking
  enum class handshaking_connection_verdict
  {
    keep,
    past_deadline, ///< still handshaking GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC after it started, whatever it sent: closed
    no_key,        ///< an inbound connection whose key exchange took GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC: closed
    inactive       ///< neither side sent a message for peer_inactivity_timeout: closed
  };

  /// What the inactive connections check knows about a connection still handshaking
  struct handshaking_connection_state
  {
    fc::time_point initiated;
    fc::time_point last_message_received;
    fc::time_point last_message_sent;
    bool awaiting_key = false; ///< an inbound connection whose key exchange hasn't completed
  };

  /// The verdict on @p connection at @p now: the deadline is checked first, then the key exchange, then inactivity
  handshaking_connection_verdict judge_handshaking_connection(const handshaking_connection_state& connection, fc::time_point now,
                                                             fc::microseconds inactivity_timeout, fc::microseconds deadline,
                                                             fc::microseconds key_exchange_timeout);

  /**
   * The network group a connection from @p address belongs to when handshaking inbound connections give way to a new
   * one: the /16 of an IPv4 address (an IPv4-mapped IPv6 address counts as the IPv4 address it maps) and the /32 of an
   * IPv6 one, the blocks a provider is normally given, so that one provider's addresses are one group however many
   * hosts they are.  The network group limits (GRAPHENE_NET_MAXIMUM_OUTBOUND_CONNECTIONS_PER_GROUP,
   * GRAPHENE_NET_MAXIMUM_GROUP_SHARE_PERCENT) count connections by it too
   */
  fc::ip::address connection_network_group_of(const fc::ip::address& address);

  /// How many inbound connections whose hello we accepted one network group may hold for an inbound hello to be
  /// accepted: GRAPHENE_NET_MAXIMUM_GROUP_SHARE_PERCENT of @p maximum_connections, rounded up
  uint32_t get_maximum_connections_per_group(uint32_t maximum_connections);

  /**
   * get_maximum_connections_per_group(@p maximum_connections), or more when @p addresses (those of the connections
   * held and of the candidates to dial, and the one asking, that count against the group limits) span fewer network
   * groups (connection_network_group_of()) than it takes to fill @p maximum_connections under it: then
   * @p maximum_connections divided by the groups they span, rounded up, so the groups there are can fill the slots.
   * @p addresses are looked at only until enough groups are found
   */
  uint32_t get_relaxed_connections_per_group(const std::vector<fc::ip::address>& addresses, uint32_t maximum_connections);

  /**
   * Whether one more connection to @p address would exceed @p maximum_connections_per_group, given the remote addresses
   * of the connections that count against the group limits (@p held_addresses, not including the new one).  Nothing is
   * when @p maximum_connections_per_group is 0.  Exemptions (address_subnet, loopback, seeds) are the caller's to apply.
   */
  bool exceeds_connections_per_group(const fc::ip::address& address, const std::vector<fc::ip::address>& held_addresses,
                                     uint32_t maximum_connections_per_group);

  /// What the node-wide limit on handshaking inbound connections knows about one it holds
  struct handshaking_inbound_connection
  {
    fc::ip::address address;
    fc::time_point initiated;
    bool hello_received = false; ///< the peer sent its hello: never closed to make room
  };

  /**
   * Which of @p connections (its index) to close so that a new inbound connection can be taken on when they are at
   * GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS, or none when every one of them has sent its hello.  Of those
   * that haven't, the network group (connection_network_group_of()) with the most of them goes first (with as many,
   * the one holding the oldest), and of that group the oldest (the first in @p connections among equals).  Key
   * exchange and time or address requests are not counted for a connection; only its hello is.
   */
  fc::optional<size_t> select_handshaking_connection_to_close(const std::vector<handshaking_inbound_connection>& connections);

  /// How the accept loop reports that accepting connections fails
  struct accept_failure_log
  {
    fc::time_point last_logged;       ///< when a failure was last logged; the epoch before the first
    uint32_t unlogged_failures = 0;   ///< the failures since then
  };

  /**
   * Counts a failed accept at @p now in @p log and returns how many failures to log now: this one and those not logged
   * before it for the first failure and for the first one @p interval after the last logged, 0 for the others.  Whether
   * it logs or not, the accept loop waits GRAPHENE_NET_ACCEPT_FAILURE_PAUSE_MS before it accepts again.
   */
  uint32_t record_accept_failure(accept_failure_log& log, fc::time_point now, fc::microseconds interval);

  /**
   * What the inactive connections check does with an active connection.  The reasons are ranked: they are checked in
   * this order, and the first that holds is the verdict (judge_active_connection())
   */
  enum class active_connection_verdict
  {
    keep,
    inactive,              ///< sent us no message for the inactivity timeout: disconnected with a reason
    sync_items_ignored,    ///< made no progress on the sync blocks we asked for within the request timeout: closed
    sync_item_ids_ignored, ///< didn't answer our request for sync item ids within the request timeout: closed
    item_request_ignored,  ///< kept us waiting for an item we asked for (requested_items::timed_out()): closed
    send_stalled,          ///< the slow-reader rule: nothing written to its socket for GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC: closed
    send_keepalive,        ///< sent us no message for half the inactivity timeout: asked for the time
    sync_stalled           ///< we need sync blocks from it, and nothing from it is processed, requested or queued: closed
  };

  /// What the inactive connections check knows about an active connection
  struct active_connection_state
  {
    fc::time_point initiated;
    fc::time_point last_message_received;
    /// when the peer last delivered a sync block we asked for, while we wait for some; nothing while we don't
    std::optional<fc::time_point> last_sync_item_received;
    /// when we asked the peer for sync item ids, while we wait for them
    std::optional<fc::time_point> sync_item_ids_requested;
    /// an item the peer kept us waiting for too long (requested_items::timed_out())
    std::optional<item_id> ignored_item;
    /// peer_connection::get_send_progress_time()
    fc::time_point send_progress = fc::time_point::maximum();
    /// we need sync items from the peer, and none of its blocks or messages are being processed, no item ids are
    /// requested from it and none it sent wait to be fetched
    bool sync_idle = false;
  };

  /// The node-wide times the inactive connections check judges active connections by
  struct active_connection_limits
  {
    fc::time_point now;
    fc::microseconds inactivity_timeout; ///< ten block intervals
    fc::microseconds keepalive_timeout;  ///< half the inactivity timeout
    fc::microseconds request_timeout;    ///< active_ignored_request_timeout_microseconds
    fc::microseconds send_stall_timeout; ///< GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC
  };

  /// The highest ranked verdict that holds for @p connection (see active_connection_verdict)
  active_connection_verdict judge_active_connection(const active_connection_state& connection,
                                                    const active_connection_limits& limits);

  /**
   * Whether the invalid-block disconnect breaker's deferral is revoked: our head, block @p head_block_number, last
   * advanced at @p last_head_advance, more than GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC before @p now.  Never before
   * the head is known to have advanced
   */
  bool breaker_stall_override_due(uint32_t head_block_number, fc::time_point last_head_advance, fc::time_point now);

  /**
   * How many transactions a fetch pass may ask a peer for: the room in its window (@p window_room,
   * transaction_size_estimate::transactions_to_request()), but no more than the room below @p in_flight_cap
   * (node_configuration::maximum_transactions_in_flight, 0 for no cap) left by the @p in_flight transactions counted
   * against it, and none while the peer's transaction fetching is inhibited (it said it was busy, or it withheld an
   * item).  The fetch pass counts against the cap the transactions waiting for validation, those requested and not
   * yet received and those it requested before this peer's turn, so the transactions waiting for validation never
   * exceed the cap; it never stops a peer's blocks
   */
  size_t transaction_fetch_window(bool inhibited, uint32_t in_flight, uint32_t in_flight_cap, size_t window_room);

  /// The fetch_items messages to send a peer for @p items: one per run of items of the same type, in order, and none with more than @p max_transactions_per_request transactions
  std::vector<std::pair<uint32_t, std::vector<item_hash_t>>> group_fetch_requests(const std::vector<item_id>& items,
                                                                                  size_t max_transactions_per_request);

  /// When the fetch items loop runs next: not before @p minimum_interval after the pass began, and at @p wake_time at the latest
  struct fetch_loop_wait
  {
    fc::microseconds minimum_interval;
    fc::time_point wake_time;
  };

  /**
   * When the fetch items loop runs after the pass that began at @p pass_start with @p gate: when a peer is unblocked
   * (@p next_peer_unblocked) or a trigger arrives, not sooner than @p configured_minimum_interval
   * (fetch_items_minimum_interval_microseconds).  While the gate withheld transactions it runs again when the next
   * minimum is due (@p next_minimum_due), since nothing tells it when the pending pool drains; while the gate is
   * closed, triggers don't wake it before then either, since nothing could be requested sooner
   */
  fetch_loop_wait next_fetch_pass(const transaction_fetch_gate& gate, fc::time_point pass_start,
                                  fc::microseconds configured_minimum_interval, fc::time_point next_peer_unblocked,
                                  fc::time_point next_minimum_due);

} } // graphene::net

FC_REFLECT(graphene::net::message_propagation_data, (received_time)(validated_time)(originating_peer));
FC_REFLECT(graphene::net::peer_status, (version)(host)(info));
