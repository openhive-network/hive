#pragma once
#include <hive/protocol/block.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/util/seeded_hash.hpp>

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/mem_fun.hpp>

#include <chainbase/chainbase.hpp>

#include <deque>
#include <functional>
#include <optional>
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
        * Its producer was not checked: it doesn't link yet (see fork_database::push_block()), or a rule that depends on
        * the state doesn't let it pass (see fork_block_checker::check()); it is no vote of the
        * witness it names, and it is not relayed. Changed only by the fork_database, which indexes it.
        */
      bool                  unchecked = false;
      /// Stored unchecked and not handed over to be relayed since (see fork_database::mark_released())
      bool                  release_pending = false;
      /**
        * Unchecked, though it passed every rule of fork_block_checker::check() but the one on the checked blocks at its
        * height (fork_block_check_result::held_at_height), or it was marked unchecked in the place of another one there:
        * an unchecked block is removed to make room only after those neither held nor backed (see
        * fork_database::push_block()). Not a key of any index
        */
      bool                  held = false;
      /**
        * Checked as a block of another branch whose witness is not one of the top voted witnesses at the branch's fork
        * point (see fork_block_checker::check()): it counts toward MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT
        * at its height, not toward MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT. Set before it is stored or as it is marked checked,
        * and anew when our chain changes below it (see fork_block_checker::refresh_kinds())
        */
      bool                  of_other_witness = false;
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
      /// the block number of an unchecked block, 0 for any other
      uint32_t get_unchecked_block_num() { return unchecked ? get_block_num() : 0; }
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
      /// What a link check (link_check_type) decides of a block
      enum class link_check_result
      {
        checked,   ///< stored as checked
        unchecked, ///< stored unchecked, as an unchecked block that links (see push_block())
        refused    ///< not stored, as refuse_branch() refuses it
      };
      /**
        * Checks an unchecked block as it links, its parent link set, before it is stored with the linked blocks; it may
        * set fork_item::of_other_witness of a block it decides is checked, and fork_item::held of one it decides is
        * unchecked. Called under the write lock: it must not call into the fork_database other than through its
        * unlocked reads, and it must not throw
        */
      typedef std::function< link_check_result( const item_ptr& item ) > link_check_type;
      /// What a promotion check (promotion_check_type) decides of an unchecked block
      struct promotion
      {
        bool     admitted = false; ///< it is marked checked
        /// the checked block at its height that is marked unchecked in its place, if any
        item_ptr displaced;
      };
      /**
        * Decides whether a linked unchecked block is marked checked (see promote()). Called under the write lock: it
        * must not call into the fork_database other than through its unlocked reads, and it must not throw
        */
      typedef std::function< promotion( const item_ptr& item ) > promotion_check_type;
      /// The maximum number of blocks that may be skipped in an out-of-order push
      const static int MAX_BLOCK_REORDERING = 1024;
      /// Unchecked blocks (see fork_item::unchecked) kept at one height at most, among the linked blocks and among the
      /// blocks that don't link yet alike
      constexpr static uint32_t MAX_UNCHECKED_BLOCKS_PER_HEIGHT = 4;
      /// Unchecked blocks kept in all at most, among the linked and among the unlinked blocks alike
      constexpr static uint32_t MAX_UNCHECKED_BLOCKS = 128;
      /// How far above the head an unchecked block may be to be kept
      constexpr static uint32_t MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD = 32;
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
      /// refuse_branch() or a link check refused, and was not stored again since
      bool                             is_discarded_block(const block_id_type& id)const;
      /// Refuses the block @p id, which is not stored: removes every block built on it, linked or not, and remembers it
      /// and them as blocks no block is to be stored on (see is_discarded_block())
      void                             refuse_branch(const block_id_type& id);
      void                             set_head(item_ptr h);
      const item_ptr                   get_head() const;
      bool                             is_known_block(const block_id_type& id)const;
      /// whether the block @p id is stored, linked or not, and unchecked
      bool                             is_unchecked_block(const block_id_type& id)const;
      /// clears the mark of the linked block @p id, setting fork_item::of_other_witness to @p of_other_witness; true if
      /// it was unchecked (nothing is changed otherwise)
      bool                             mark_checked(const block_id_type& id, bool of_other_witness = false);
      /// Under one write lock: clears the mark of the linked unchecked block @p id, setting fork_item::of_other_witness
      /// to @p of_other_witness, if @p check admits it; the block @p check displaces, a checked block at the same height,
      /// is marked unchecked, so the unchecked blocks at that height stay as many. True if @p id was marked checked
      bool                             promote(const block_id_type& id, bool of_other_witness, const promotion_check_type& check);
      /**
        * The backing of the linked block @p id: the height of the highest checked block not of
        * fork_item::of_other_witness (a block of a top voted witness) that builds on it, directly or through any blocks,
        * checked or not; 0 if none does. A block is backed when it is not 0, and of two backed blocks the one with the
        * higher backing is backed deeper. Walks the blocks built on @p id once
        */
      uint32_t                         backing_unlocked(const block_id_type& id) const;
      /// marks the linked checked block @p id unchecked and held (fork_item::held); true if it was checked
      bool                             hold(const block_id_type& id);
      /// sets fork_item::of_other_witness of the linked checked block @p id
      void                             set_of_other_witness(const block_id_type& id, bool of_other_witness);
      /// clears the release mark (fork_item::release_pending) of the linked checked block @p id; true if it was set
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
        *  Stores @p full_block, marked unchecked if @p unchecked (see fork_item::unchecked), held if @p held as well
        *  (see fork_item::held). When the blocks an unchecked block would be stored with are at
        *  MAX_UNCHECKED_BLOCKS_PER_HEIGHT or MAX_UNCHECKED_BLOCKS, an unchecked block is removed to make room, with
        *  every block built on it (see make_room_for_unchecked_block()): of those neither backed (backing_unlocked())
        *  nor held, nor built on by a held block, the one stored first; failing that, of the held ones not backed, the
        *  one stored first. A backed block is never removed so, nor are the parent of the new
        *  block and the head, with their unchecked ancestors. Without one, and above
        *  MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD, the block is dropped, without an exception; so is a block linked by it
        *  that can't be stored either.  With @p link_check, an unchecked block that links (the block itself or
        *  one stored before that links to it) is stored as @p link_check decides: checked, unchecked (under the bounds
        *  above, among the linked blocks), or not at all.  A checked block is stored with @p of_other_witness (see
        *  fork_item::of_other_witness).
        *  @return the new head block ( the longest fork ), or nothing if the block was dropped
        *  @throws unlinkable_block_exception if the block was stored among the blocks that don't link yet
        */
      item_ptr            push_block(const std::shared_ptr<full_block_type>& full_block, bool unchecked = false,
                                     const link_check_type& link_check = link_check_type(),
                                     bool of_other_witness = false, bool held = false);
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

      struct block_id;
      struct block_num;
      struct by_previous;
      struct by_unchecked_block_num;
      typedef boost::multi_index_container<
        item_ptr,
        boost::multi_index::indexed_by<
          boost::multi_index::hashed_unique<boost::multi_index::tag<block_id>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::get_block_id>, block_id_hash>,
          boost::multi_index::hashed_non_unique<boost::multi_index::tag<by_previous>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::previous_id>, block_id_hash>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<block_num>, boost::multi_index::mem_fun<fork_item, uint32_t, &fork_item::get_block_num>>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<by_unchecked_block_num>, boost::multi_index::mem_fun<fork_item, uint32_t, &fork_item::get_unchecked_block_num>>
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
      /** @return false if the item is unchecked and was dropped, being over the bounds of the unchecked blocks, or
        *  refused by @p link_check */
      bool _push_block(const item_ptr& b, const link_check_type& link_check);
      void _push_next(const item_ptr& newly_inserted, const link_check_type& link_check);
      /// whether @p index has room for one more unchecked block @p item, after removing unchecked blocks no checked
      /// block builds on if need be (see push_block())
      bool make_room_for_unchecked_block(fork_multi_index_type& index, const item_ptr& item);
      /// removes from @p index the unchecked block of [ @p begin, @p end ) that may make room for @p item, with every
      /// block built on it (see push_block()); false if none. Walks the linked blocks from the highest down to the
      /// lowest unchecked one once, and [ @p begin, @p end ) once
      template< typename Iterator >
      bool remove_unchecked_block(fork_multi_index_type& index, Iterator begin, Iterator end, const item_ptr& item);
      void remember_discarded_block(const block_id_type& id);
      /// removes the block @p first_block_id and every block built on it, linked or not; with @p lasting they are
      /// remembered (see is_discarded_block())
      void remove_branch(const block_id_type& first_block_id, bool lasting);

      uint32_t                 _max_size = 1024;
      uint64_t                 _next_stored_order = 0;
      /// ids of discarded blocks, the oldest first, and the same ids searchable
      std::deque<block_id_type> _discarded_block_ids;
      std::unordered_set<block_id_type, block_id_hash> _discarded_block_id_set;

      fork_multi_index_type    _unlinked_index;
      fork_multi_index_type    _index;
      item_ptr                 _head;
  };

} } // hive::chain
