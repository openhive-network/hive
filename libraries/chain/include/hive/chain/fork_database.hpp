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

      fork_database();
      void reset();

      void                             start_block(const std::shared_ptr<full_block_type>& full_block);
      void                             remove(block_id_type b);
      /// Makes @p new_head the head, then removes the block @p first_block_id and every linked block built on it;
      /// @p new_head must not be one of them
      void                             discard_branch(const block_id_type& first_block_id, item_ptr new_head);
      void                             set_head(item_ptr h);
      const item_ptr                   get_head() const;
      bool                             is_known_block(const block_id_type& id)const;
      item_ptr                         fetch_block_unlocked(const block_id_type& id, bool search_linked_blocks_only = false)const;
      item_ptr                         fetch_block(const block_id_type& id, bool search_linked_blocks_only = false) const;
      vector<item_ptr>                 fetch_block_by_number_unlocked(uint32_t num) const;
      vector<item_ptr>                 fetch_block_by_number(uint32_t n)const;
      /// blocks no stored block builds on, ordered by block number, then block id
      vector<item_ptr>                 fetch_heads() const;
      uint32_t                         get_last_irreversible_block_num() const;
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
        *  @return the new head block ( the longest fork )
        */
      item_ptr            push_block(const std::shared_ptr<full_block_type>& full_block);
      item_ptr            head()const;
      item_ptr            head_unlocked()const;
      uint32_t                         get_oldest_block_num_unlocked()const;
      void                             pop_block();

      /**
        *  Given two head blocks, return two branches of the fork graph that
        *  end with a common ancestor (same prior block)
        */
      pair<branch_type, branch_type>   fetch_branch_from(block_id_type first, block_id_type second)const;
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
      typedef boost::multi_index_container<
        item_ptr,
        boost::multi_index::indexed_by<
          boost::multi_index::hashed_unique<boost::multi_index::tag<block_id>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::get_block_id>, block_id_hash>,
          boost::multi_index::hashed_non_unique<boost::multi_index::tag<by_previous>, boost::multi_index::mem_fun<fork_item, const block_id_type&, &fork_item::previous_id>, block_id_hash>,
          boost::multi_index::ordered_non_unique<boost::multi_index::tag<block_num>, boost::multi_index::mem_fun<fork_item, uint32_t, &fork_item::get_block_num>>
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
      /** @return a pointer to the newly pushed item */
      void _push_block(const item_ptr& b );
      void _push_next(const item_ptr& newly_inserted);

      uint32_t                 _max_size = 1024;

      fork_multi_index_type    _unlinked_index;
      fork_multi_index_type    _index;
      item_ptr                 _head;
  };

} } // hive::chain
