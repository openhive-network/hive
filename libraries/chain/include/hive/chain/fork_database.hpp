#pragma once
#include <hive/protocol/block.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/util/seeded_hash.hpp>

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/composite_key.hpp>

#include <chainbase/chainbase.hpp>

#include <deque>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace hive { namespace chain {

  using hive::protocol::account_name_type;
  using hive::protocol::block_id_type;
  using hive::protocol::signed_block;
  using hive::protocol::signed_block_header;

  struct fork_item
  {
    public:
      weak_ptr<fork_item>   prev;
      /**
        * Used to flag a block as invalid and prevent other blocks from
        * building on top of it.
        */
      bool                  invalid = false;
      /**
        * Its producer signature was not checked against the state of the block it builds on: it is no vote of the
        * witness it names, and it is not relayed. Changed only by the fork_database, which indexes it.
        */
      bool                  unchecked = false;
      /// Stored unchecked and not handed over to be relayed since (see fork_database::mark_released())
      bool                  release_pending = false;
      /**
        * Stored unchecked as a block of a sync, on a stored parent: held by the connection it came from (sync_peer), to
        * that connection's share of the byte budget of such blocks (fork_database::set_sync_block_budget()), instead of
        * the bounds of the other unchecked blocks. Changed only by the fork_database, which indexes it.
        */
      bool                  by_sync = false;
      /**
        * Of an unchecked block of a sync: the token of the connection that delivered it, or that the fork_database
        * passed it to (see fork_database::discard_sync_blocks()); 0 for any other. Changed only by the fork_database,
        * which indexes it.
        */
      uint64_t              sync_peer = 0;
      /// The order the fork_database stored it in among the blocks it stored, the oldest lowest
      uint64_t              stored_order = 0;
      std::shared_ptr<full_block_type> full_block;

    private:
      fork_item(){}
    public:
      fork_item(const std::shared_ptr<full_block_type>& full_block) : full_block(full_block) {}

      const signed_block& get_block() { return full_block->get_block(); }
      const signed_block_header& get_block_header() { return full_block->get_block_header(); }
      const block_id_type& previous_id() { return get_block_header().previous; }
      const block_id_type& get_block_id() { return full_block->get_block_id(); }
      uint32_t get_block_num() { return full_block->get_block_num(); }
      /// the block number of an unchecked block held to the bounds of unchecked blocks (not by_sync), 0 for any other
      uint32_t get_unchecked_block_num() { return unchecked && !by_sync ? get_block_num() : 0; }
      /// the connection holding an unchecked block stored by_sync, 0 for any other block
      uint64_t get_sync_owner() { return unchecked && by_sync ? sync_peer : 0; }
      /// what the block counts against the budget of unchecked sync blocks: its serialized size while it is one of them
      size_t get_sync_block_bytes() { return unchecked && by_sync ? full_block->get_uncompressed_block_size() : 0; }
  };
  typedef shared_ptr<fork_item> item_ptr;

  struct forkdb_lock_exception : public chainbase::lock_exception
  {
    explicit forkdb_lock_exception() {}
    virtual ~forkdb_lock_exception() {}

    virtual const char* what() const noexcept { return "Unable to acquire forkdb lock"; }
  };

  /**
    *  As long as blocks are pushed in order the fork
    *  database will maintain a linked tree of all blocks
    *  that branch from the start_block.  The tree will
    *  have a maximum depth of 1024 blocks after which
    *  the database will start lopping off forks.
    *
    *  Every time a block is pushed into the fork DB the
    *  block with the highest block_num will be returned.
    */
  class fork_database
  {
    public:
      typedef vector<item_ptr> branch_type;
      /// The maximum number of blocks that may be skipped in an out-of-order push
      const static int MAX_BLOCK_REORDERING = 1024;
      /// Unchecked blocks (see fork_item::unchecked) kept at one height at most, among the linked blocks and among the
      /// blocks that don't link yet alike; blocks stored by_sync (see fork_item::by_sync) are counted among the blocks
      /// of the connection holding them only, against this bound but not against the two below (each branch at a
      /// height is a head that every irreversibility check walks)
      constexpr static uint32_t MAX_UNCHECKED_BLOCKS_PER_HEIGHT = 4;
      /// Unchecked blocks kept in all at most, among the linked and among the unlinked blocks alike
      constexpr static uint32_t MAX_UNCHECKED_BLOCKS = 128;
      /// How far above the head an unchecked block may be to be kept
      constexpr static uint32_t MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD = 32;
      /// Default of the byte budget of the blocks stored by_sync (see set_sync_block_budget())
      constexpr static uint64_t DEFAULT_SYNC_BLOCK_BUDGET = 256 * 1024 * 1024;
      /// The least share of that budget one connection may hold, however many connections hold blocks stored by_sync
      constexpr static uint64_t MIN_SYNC_BLOCK_SHARE = 8 * 1024 * 1024;
      /// The least time between two log lines saying that a block was not stored for the budget of sync blocks
      constexpr static uint32_t SYNC_BLOCK_BUDGET_LOG_INTERVAL_SECONDS = 60;
      /// Ids of blocks removed by discard_branch() remembered at most (see is_discarded_block()), the oldest forgotten first
      constexpr static uint32_t MAX_DISCARDED_BLOCK_IDS = 1024;

      fork_database();
      void reset();

      void                             start_block(const std::shared_ptr<full_block_type>& full_block);
      /// Removes the block @p b alone: a block built on it keeps a parent link that expires. A block that failed is
      /// removed with discard_branch()
      void                             remove(block_id_type b);
      /// Makes @p new_head the head, then removes the block @p first_block_id and every block built on it, linked or
      /// not; @p new_head must be stored and not one of them. With @p lasting (the blocks can never be applied, not
      /// only failed on this node) their ids are remembered (see is_discarded_block())
      void                             discard_branch(const block_id_type& first_block_id, item_ptr new_head, bool lasting);
      /// whether the block @p id is one of the last MAX_DISCARDED_BLOCK_IDS blocks discard_branch() removed as lasting,
      /// and was not stored again since
      bool                             is_discarded_block(const block_id_type& id)const;
      void                             set_head(item_ptr h);
      const item_ptr                   get_head() const;
      bool                             is_known_block(const block_id_type& id)const;
      /// whether the block @p id is stored, linked or not, and unchecked
      bool                             is_unchecked_block(const block_id_type& id)const;
      /// clears the mark of the linked block @p id; true if it was unchecked
      bool                             mark_checked(const block_id_type& id);
      /// clears the release mark (fork_item::release_pending) of the linked block @p id; true if it was set
      bool                             mark_released(const block_id_type& id);
      /// whether a block that doesn't link yet builds on the block @p id
      bool                             has_unlinked_child(const block_id_type& id)const;
      item_ptr                         fetch_block_unlocked(const block_id_type& id, bool search_linked_blocks_only = false)const;
      item_ptr                         fetch_block(const block_id_type& id, bool search_linked_blocks_only = false) const;
      vector<item_ptr>                 fetch_block_by_number_unlocked(uint32_t num) const;
      vector<item_ptr>                 fetch_block_by_number(uint32_t n)const;
      /// blocks no stored block builds on, ordered by block number, then block id
      vector<item_ptr>                 fetch_heads() const;
      uint32_t                         get_last_irreversible_block_num() const;
      /// the highest block of each witness, unchecked blocks left out
      std::map<account_name_type, block_id_type> get_last_block_generated_by_each_witness() const;
      /// Sets the bytes (serialized block sizes) the blocks stored by_sync and still unchecked may take in all; blocks
      /// stored before are kept
      void                             set_sync_block_budget(uint64_t bytes);
      /// the bytes the blocks stored by_sync and still unchecked take (see fork_item::get_sync_block_bytes())
      uint64_t                         get_sync_block_bytes() const;
      /// the bytes of those the connection @p sync_peer holds
      uint64_t                         get_sync_block_bytes_of(uint64_t sync_peer) const;
      /**
        *  Removes the blocks stored by_sync that the connection @p sync_peer holds, each with the blocks built on it;
        *  a block the head's branch has is kept, and so is a block a block another connection holds builds on, which
        *  that connection holds from then on (the lower blocks of a branch one connection delivered and another
        *  continued are not lost with the first one)
        */
      void                             discard_sync_blocks(uint64_t sync_peer);

      // These functions are similar to the corresponding versions in `database`,
      // except the database versions work off the `dynamic_global_properties_object`
      // (thus requiring a chainbase read lock), whereas these work off the fork
      // database's head block, only needing a fork_database read lock.
      // As such, there may be times while the chain is applying a block that these
      // functions disagree about what the head block is, so it's not appropriate
      // to rely on these values when, e.g, evaluating blocks or transactions.
      // They're good enough for the p2p layer, though.
      time_point_sec   head_block_time(fc::microseconds wait_for_microseconds = fc::microseconds())const;
      uint32_t         head_block_num(fc::microseconds wait_for_microseconds = fc::microseconds())const;
      block_id_type    head_block_id(fc::microseconds wait_for_microseconds = fc::microseconds())const;

      /**
        *  Stores @p full_block, marked unchecked if @p unchecked (see fork_item::unchecked). When the blocks an unchecked
        *  block would be stored with are at MAX_UNCHECKED_BLOCKS_PER_HEIGHT or MAX_UNCHECKED_BLOCKS, an unchecked block
        *  no stored block builds on is removed to make room (see make_room_for_unchecked_block()); without one, and
        *  above MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD, the block is dropped, without an exception; so is a block linked
        *  by it that can't be stored either.
        *  An unchecked block of a sync that the connection @p sync_peer (not 0) delivered is stored by_sync (see
        *  fork_item::by_sync) instead, held by that connection, on a stored and linked parent. Of those bounds only
        *  MAX_UNCHECKED_BLOCKS_PER_HEIGHT applies to it, counted among the blocks that connection holds; the blocks a
        *  connection holds take at most its share of the budget of such blocks (see set_sync_block_budget()): the
        *  budget divided by the number of connections holding any, the new one counted, but not less than
        *  MIN_SYNC_BLOCK_SHARE. With the budget full, a connection holding more than its share, else the connection
        *  whose highest block held is the lowest, below the height the block takes its own connection to, has its
        *  blocks removed (see discard_sync_blocks()) until the block fits. Nothing else is removed for it, so what a
        *  connection holds of a branch is the lowest part of it, linked.
        *  @return the new head block ( the longest fork ), or nothing if the block was dropped
        *  @throws unlinkable_block_exception if the block was stored among the blocks that don't link yet
        *  @throws sync_block_refused_exception if the block is of a sync, to be stored by_sync, and was not stored: its
        *          parent is not stored, its connection holds MAX_UNCHECKED_BLOCKS_PER_HEIGHT blocks at its height or
        *          its share of the budget, or the budget has no room for it
        */
      item_ptr            push_block(const std::shared_ptr<full_block_type>& full_block, bool unchecked = false,
                                     uint64_t sync_peer = 0);
      item_ptr            head()const;
      item_ptr            head_unlocked()const;
      uint32_t                         get_oldest_block_num_unlocked()const;
      void                             pop_block();

      /**
        *  Given two head blocks, return two branches of the fork graph that
        *  end with a common ancestor (same prior block); nothing if one of them can't be followed down to it, as its
        *  lower blocks are no longer stored
        */
      std::optional<pair<branch_type, branch_type>> fetch_branch_from(block_id_type first, block_id_type second)const;
      item_ptr                         walk_main_branch_to_num_unlocked( uint32_t block_num )const;
      item_ptr                         walk_main_branch_to_num( uint32_t block_num )const;
      item_ptr                         fetch_block_on_main_branch_by_number( uint32_t block_num, fc::microseconds wait_for_microseconds = fc::microseconds() )const;
      item_ptr                         fetch_block_on_main_branch_by_number_unlocked( uint32_t block_num )const;
      vector<fork_item>                fetch_block_range_on_main_branch_by_number( const uint32_t first_block_num, const uint32_t count, fc::microseconds wait_for_microseconds = fc::microseconds() )const;
      std::vector<block_id_type> get_blockchain_synopsis(block_id_type reference_point, uint32_t number_of_blocks_after_reference_point, /* out */ fc::optional<uint32_t>& blocks_number_needed_from_block_log)const;

      /**
        * Keyed with a random seed of its own (see util::seeded_hash): unlinked blocks come from peers, and their ids
        * must not decide bucket placement. Bucket order is process-specific, so the hashed indexes are only searched;
        * anything that walks the database walks the block_num index.
        */
      struct block_id_hash
      {
        size_t operator()( const block_id_type& id )const
        {
          return static_cast< size_t >( _hash( id.data(), id.data_size() ) );
        }

      private:
        util::seeded_hash _hash;
      };

      /// the keys of the by_sync_owner index: composite_key hands its extractors the stored item_ptr
      struct sync_owner_of
      {
        typedef uint64_t result_type;
        uint64_t operator()( const item_ptr& item )const { return item->get_sync_owner(); }
      };
      struct block_num_of
      {
        typedef uint32_t result_type;
        uint32_t operator()( const item_ptr& item )const { return item->get_block_num(); }
      };

      struct block_id;
      struct block_num;
      struct by_previous;
      struct by_unchecked_block_num;
      struct by_sync_owner;
      typedef boost::multi_index_container<
        item_ptr,
        boost::multi_index::indexed_by<
          boost::multi_index::hashed_unique<boost::multi_index::tag<block_id>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::get_block_id>, block_id_hash>,
          boost::multi_index::hashed_non_unique<boost::multi_index::tag<by_previous>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::previous_id>, block_id_hash>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<block_num>, boost::multi_index::mem_fun<fork_item, uint32_t, &fork_item::get_block_num>>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<by_unchecked_block_num>, boost::multi_index::mem_fun<fork_item, uint32_t, &fork_item::get_unchecked_block_num>>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<by_sync_owner>,
            boost::multi_index::composite_key<item_ptr, sync_owner_of, block_num_of>>
        >
      > fork_multi_index_type;

      void set_max_size( uint32_t s );

#define DEBUG_FORKDB_LOCK_TIMES
      class int_incrementer2
      {
        public:
          int_incrementer2( std::atomic<int32_t>& target) : _target(target)
          {
            ++_target;
            _start_locking = fc::time_point::now();
          }
          int_incrementer2( int_incrementer2& ii) : _target(ii._target), _start_locking(ii._start_locking) { ++_target; }
          ~int_incrementer2()
          {
            --_target;
            fc::microseconds fork_lock_duration = fc::time_point::now() - _start_locking;
            fc_dlog(fc::logger::get("chainlock"), "Took ${held}us to get and release fork_lock", ("held", fork_lock_duration.count()));
          }
          int32_t get()const { return _target; }

        private:
          std::atomic<int32_t>& _target;
          fc::time_point _start_locking;
      };

      template< typename Lambda >
      auto with_read_lock( Lambda&& callback, fc::microseconds wait_for_microseconds = fc::microseconds() ) const -> decltype( (*(Lambda*)nullptr)() )
      {
        chainbase::read_lock lock(_rw_lock, boost::defer_lock_t());

        fc_dlog(fc::logger::get("chainlock"), "trying to get fork_read_lock, read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count}", 
                ("_read_lock_count", _read_lock_count.load())("_write_lock_count", _write_lock_count.load()));
#ifdef DEBUG_FORKDB_LOCK_TIMES
        BOOST_ATTRIBUTE_UNUSED
        int_incrementer2 ii(_read_lock_count);
#endif
        if (wait_for_microseconds == fc::microseconds())
          lock.lock();
        else if (!lock.try_lock_for(boost::chrono::microseconds(wait_for_microseconds.count()))) // use lock with timeout
        {
          fc_wlog(fc::logger::get("chainlock"),"timedout getting fork_read_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count}",
                  ("_read_lock_count", _read_lock_count.load())("_write_lock_count", _write_lock_count.load()));
          CHAINBASE_THROW_EXCEPTION( forkdb_lock_exception() );
        }

        fc_dlog(fc::logger::get("chainlock"),"got fork_read_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count}",
                ("_read_lock_count", _read_lock_count.load())("_write_lock_count", _write_lock_count.load()));
      
        return callback();
      }

      template< typename Lambda >
      auto with_write_lock( Lambda&& callback ) -> decltype( (*(Lambda*)nullptr)() )
      {
        chainbase::write_lock lock(_rw_lock, boost::defer_lock_t());
        fc_dlog(fc::logger::get("chainlock"), "trying to get fork_write_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count}", 
                ("_read_lock_count", _read_lock_count.load())("_write_lock_count", _write_lock_count.load()));
#ifdef DEBUG_FORKDB_LOCK_TIMES
        BOOST_ATTRIBUTE_UNUSED
        int_incrementer2 ii(_write_lock_count);
#endif
        lock.lock();
        fc_dlog(fc::logger::get("chainlock"),"got fork_write_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count}",
                ("_read_lock_count", _read_lock_count.load())("_write_lock_count", _write_lock_count.load()));
        return callback();
      }

    private:
      mutable chainbase::read_write_mutex _rw_lock;
      mutable std::atomic<int32_t> _read_lock_count = {0};
      mutable std::atomic<int32_t> _write_lock_count = {0};

    private:
      /// what _push_block() did with a block
      enum class push_outcome
      {
        stored,
        dropped,                ///< unchecked, over the bounds of the unchecked blocks
        // to be stored by_sync, and not stored:
        sync_block_without_parent,  ///< its parent is not stored
        sync_block_height_full,     ///< its connection holds MAX_UNCHECKED_BLOCKS_PER_HEIGHT blocks at its height
        over_sync_block_share,      ///< its connection's share of the budget has no room for it
        over_sync_block_budget      ///< the budget has no room for it
      };
      push_outcome _push_block(const item_ptr& b );
      void _push_next(const item_ptr& newly_inserted);
      /// whether @p index has room for one more unchecked block @p item, after removing unchecked blocks nobody builds
      /// on if need be (see push_block())
      bool make_room_for_unchecked_block(fork_multi_index_type& index, const item_ptr& item);
      /// removes from @p index the unchecked block of [ @p begin, @p end ) that may make room for @p item; false if none
      template< typename Iterator >
      bool remove_unchecked_block(fork_multi_index_type& index, Iterator begin, Iterator end, const item_ptr& item);
      void remember_discarded_block(const block_id_type& id);
      /// whether _index has room for the block @p item, stored by_sync: at its height and in its connection's share
      /// and the budget of such blocks, after removing the blocks of other connections if need be (see push_block());
      /// a refusal for the share or the budget is logged, rate-limited
      push_outcome make_room_for_sync_block(const item_ptr& item);
      /// the share of the budget of the blocks stored by_sync that the connection @p sync_peer may hold (see push_block())
      uint64_t sync_block_share(uint64_t sync_peer) const;
      /// the connection, not one of @p passed_over, whose blocks make room in the budget for @p item (see push_block());
      /// 0 if none may
      uint64_t sync_peer_to_make_room_for(const item_ptr& item, const std::set<uint64_t>& passed_over) const;
      /// get_sync_block_bytes_of() without the lock
      uint64_t get_sync_block_bytes_of_unlocked(uint64_t sync_peer) const;
      /// the highest block number of the blocks stored by_sync that @p sync_peer holds; 0 if it holds none
      uint32_t highest_sync_block_num_of(uint64_t sync_peer) const;
      /// discard_sync_blocks() without the lock; @p child, not stored yet, counts as a block built on its parent
      void discard_sync_blocks_unlocked(uint64_t sync_peer, const item_ptr& child = item_ptr());
      /// discard_branch() without the lock and without a change of the head
      void discard_branch_unlocked(const block_id_type& first_block_id, bool lasting);
      /// removes the linked block @p id from _index, keeping the counts of the bytes of sync blocks in step
      void erase_linked_block(const block_id_type& id);
      /// counts @p item, about to be stored or to change hands, in the bytes of sync blocks and of its connection
      void count_sync_block(const item_ptr& item);
      /// takes @p item, about to leave _index, to be checked or to change hands, out of those counts
      void uncount_sync_block(const item_ptr& item);

      uint32_t                 _max_size = 1024;
      uint64_t                 _next_stored_order = 0;
      uint64_t                 _sync_block_budget = DEFAULT_SYNC_BLOCK_BUDGET;
      /// the sum of fork_item::get_sync_block_bytes() over _index; the blocks of _unlinked_index are never by_sync
      uint64_t                 _sync_block_bytes = 0;
      /// the same sum per connection (fork_item::get_sync_owner()), for the connections holding any
      std::unordered_map<uint64_t, uint64_t> _sync_block_bytes_by_peer;
      fc::time_point           _last_sync_block_budget_log_time;
      /// ids of discarded blocks, the oldest first, and the same ids searchable
      std::deque<block_id_type> _discarded_block_ids;
      std::unordered_set<block_id_type, block_id_hash> _discarded_block_id_set;

      fork_multi_index_type    _unlinked_index;
      fork_multi_index_type    _index;
      item_ptr                 _head;
  };

} } // hive::chain
