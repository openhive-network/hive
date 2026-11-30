#pragma once

#include <hive/chain/block_write_interface.hpp>

#include <hive/chain/fork_db_block_reader.hpp>
#include <hive/chain/fork_database.hpp>

#include <hive/chain/database.hpp>
#include <appbase/application.hpp>

#include <mutex>

namespace hive { namespace chain {

  class block_storage_i;
  class fork_database;
  using appbase::application;

  class sync_block_writer : public block_write_i
  {
  public:
    sync_block_writer( block_storage_i& blw, database& db, application& app );
    virtual ~sync_block_writer() = default;

    virtual void on_state_independent_data_initialized() override;

    virtual const block_read_i& get_block_reader() override;

    virtual void store_block( uint32_t current_irreversible_block_num,
                              uint32_t state_head_block_number ) override;

    virtual void pop_block() override;

    virtual std::optional<new_last_irreversible_block_t> find_new_last_irreversible_block(
      const std::vector<const witness_object*>& scheduled_witness_objects,
      const std::map<account_name_type, block_id_type>& last_fast_approved_block_by_witness,
      const unsigned witnesses_required_for_irreversiblity,
      const uint32_t old_last_irreversible ) const override;

    void set_is_at_live_sync() { _is_at_live_sync = true; }
    bool is_unchecked_block( const block_id_type& id ) const { return _fork_db.is_unchecked_block( id ); }
    void on_reindex_start();
    void on_reindex_end( const std::shared_ptr<full_block_type>& end_block );
    void close();

    using apply_block_t = std::function<
      void ( const std::shared_ptr< full_block_type >& full_block,
            uint32_t skip, const block_flow_control* block_ctrl ) >;
    /// Returns number of block on head after popping.
    using pop_block_t = std::function< uint32_t ( const block_id_type end_block ) >;
    /// Takes a block whose producer signature was checked once it was applied, after it was kept unchecked
    using block_release_t = std::function< void ( const std::shared_ptr< full_block_type >& full_block ) >;

    /**
     * Sets what each block kept unchecked (fork_item::unchecked) is handed to once it is applied with its producer
     * signature checked, other than the pushed block: in a fork switch once the switch succeeded, so a block applied
     * in a switch that is reverted is handed over by a later switch that applies it and succeeds.  Each block is
     * handed over once.  Called on the writer thread; it must not block.  Thread safe
     */
    void set_block_release_callback( block_release_t release );

    /// Sets the bytes the blocks of a sync kept unchecked may take in the fork database (see
    /// fork_database::set_sync_block_budget())
    void set_sync_unchecked_blocks_budget( uint64_t bytes );
    /// Removes the blocks of a sync kept unchecked that the connection @p sync_peer holds (see
    /// fork_database::discard_sync_blocks()); on the writer thread, between pushes
    void discard_sync_blocks( uint64_t sync_peer );

    /**
     * @brief The part of push_block() that the state with the pending transactions decides as the state of the head
     *        block would: called before push_block(), it handles a block that doesn't change the state, so that the
     *        pending transactions needn't be taken out and applied again.  That is a block on the head whose producer
     *        signature doesn't match, refused as push_block() refuses it, and a block on another branch, not above the
     *        head and building no stored branch, kept unchecked by push_block().
     * @return true if the block was handled so, and push_block() is not to be called
     */
    bool push_block_without_state_change( const std::shared_ptr<full_block_type>& full_block,
      const block_flow_control& block_ctrl, uint32_t state_head_block_num,
      const block_id_type& state_head_block_id, uint32_t skip );

    /**
     * @brief A new block arrived and is being pushed into state. Check whether it extends current
     *        fork or creates another (longer one). Switch forks if necessary. Call provided
     *        callbacks to apply or pop any block in the process.
     *        A block on the head whose producer signature doesn't match the key its witness has in the state is not
     *        stored: refused (block_flow_control::on_fork_refuse()) when the block control refuses such blocks
     *        quietly, left to fail when applied otherwise.  A block on another branch, or one that doesn't link,
     *        unless signed with the key of a witness of the current or the next schedule, is kept unchecked
     *        (fork_database::push_block(), block_flow_control::on_fork_unchecked()); one of a sync is kept so, held by
     *        the connection that delivered it (block_flow_control::get_sync_peer()) within its share of the budget
     *        of such blocks, and one not stored throws sync_block_refused_exception, so that the sync with that
     *        connection pauses.  A block linked by the pushed one
     *        that builds on the head once its parent is applied and doesn't match is removed with the blocks built on
     *        it, without an exception.  Without skip_witness_signature only.
     *        A block that builds on a block removed as one that can't be applied (fork_database::is_discarded_block()),
     *        and a block whose branch can't be followed down to the head (a lower block's parent is no longer stored)
     *        is refused (block_flow_control::on_fork_refuse()), without an exception; so is a block completing a
     *        branch whose switch is refused (see switch_forks()).  A block that fails is removed with every block
     *        built on it.
     * @param full_block the new block
     * @param block_ctrl use to report appropriate events
     * @param state_head_block_num refers to head block as stored in state
     * @param state_head_block_id refers to head block as stored in state
     * @param skip flags to be passed to apply block callback
     * @param apply_block_extended call when trying to build a fork
     * @param pop_block_extended call when trying to rewind a fork
     * @return true if the forks have been switched as a result of this push.
     */
    bool push_block(const std::shared_ptr<full_block_type>& full_block,
      const block_flow_control& block_ctrl, uint32_t state_head_block_num,
      block_id_type state_head_block_id, const uint32_t skip, apply_block_t apply_block_extended,
      pop_block_t pop_block_extended );

    /**
     * @brief Used during transaction fast confirmation.
     *        Other than that a part of push_block implementation.
     * @param new_head_block_id id of the new (fork) head candidate
     * @param new_head_block_num num of the new (fork) head candidate
     * @param skip flags to be passed to apply block callback
     * @param pushed_block_ctrl use to report appropriate events
     * @param original_head_block_id id of current/former (fork) head
     * @param original_head_block_number num of current/former (fork) head
     * @param apply_block_extended call when trying to build a fork
     * @param pop_block_extended call when trying to rewind a fork
     * @return false if the switch was refused because it would pop the last irreversible block, or the new branch
     *         can't be followed down to the original one (its lower blocks are no longer stored): nothing was popped
     *         or applied, the head of the fork database is the original head again and the blocks of the new branch
     *         (and any built on them) are removed from it. False as well, without an exception, if the switch failed
     *         at a block kept unchecked (fork_item::unchecked) other than the pushed block, unless the pushed block was
     *         applied below it and stays applied: true then. For a pushed sync block (block_flow_control::
     *         is_sync_block()) not applied below the failed one, whose peer listed the failed block in its chain, only a
     *         failure the block itself causes (a failed check, not a failure of a plugin, of the node's storage or of a
     *         hardfork the node doesn't know) throws; another one is a refusal too, wherever it failed. True if the
     *         switch was made; a switch that failed
     *         otherwise throws. A switch that fails removes the failed block and every
     *         block built on it, and goes back to the original branch when that is longer than what was applied and
     *         can still be restored.
     */
    bool switch_forks( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
      uint32_t skip, const block_flow_control* pushed_block_ctrl,
      const block_id_type original_head_block_id, const uint32_t original_head_block_number,
      apply_block_t apply_block_extended, pop_block_t pop_block_extended );

  private:
    /// The higher of the fork database's oldest block (nothing below it can be restored) and the state's last
    /// irreversible block (no undo state is kept for it or below)
    uint32_t get_last_irreversible_block_num() const;

    /// Throws block_body_mismatch_exception if the body of @p full_block doesn't match its header (unless skipped)
    void check_merkle_root( const full_block_type& full_block, uint32_t skip ) const;
    /// Whether @p full_block is signed with the key the witness it names has in the state
    bool is_signed_by_named_witness( const full_block_type& full_block ) const;
    /// is_signed_by_named_witness(), by a witness of the current or the next witness schedule
    bool is_signed_by_scheduled_witness( const full_block_type& full_block ) const;
    /// Logs, once per height, that @p full_block, built on the head, is not applied: its producer signature doesn't match
    void log_refused_block( const full_block_type& full_block );
    /// Stores @p full_block in the fork database (see fork_database::push_block()), held by the connection that
    /// delivered it if @p block_ctrl is one of a sync; nothing if it was dropped
    /// @throws unlinkable_block_exception or sync_block_refused_exception as fork_database::push_block()
    item_ptr store_in_fork_db( const std::shared_ptr<full_block_type>& full_block, const block_flow_control& block_ctrl,
                               bool unchecked );
    /// Refuses the switch to the branch of @p new_head_block_id, making the original head the head again
    bool refuse_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
                        const block_id_type& first_block_id, const block_id_type& original_head_block_id,
                        const std::string& reason );
    /// Logs, once per height of @p new_head_block_num, that the switch to that branch is refused for @p reason
    void log_refused_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num, const std::string& reason );
    /// Refuses @p full_block (block_flow_control::on_fork_refuse()) if it builds on a block discarded as one that can't
    /// be applied (fork_database::is_discarded_block()); true if it did
    bool refuse_block_on_discarded_block( const full_block_type& full_block, const block_flow_control& block_ctrl ) const;
    /// Clears the unchecked mark of the applied block @p item; true if its producer signature was checked as it was applied
    bool mark_checked( const item_ptr& item, uint32_t skip );
    /// Hands those of @p items not handed over yet (fork_item::release_pending) to the block release callback
    void release_blocks( const std::vector< item_ptr >& items );

    block_storage_i&      _block_storage;
    fork_db_block_reader  _reader;
    fork_database         _fork_db;
    bool                  _is_at_live_sync = false;
    uint32_t              _last_refused_switch_head_num = 0; /// so a refused switch is logged once per height
    uint32_t              _last_refused_block_num = 0; /// so a refused block is logged once per height
    uint32_t              _last_collision_block_num = 0; /// so a block number collision is logged once per height
    std::mutex            _block_release_mutex;
    block_release_t       _block_release;
    database&             _db; /// Needed only for notification purposes.
    application&          _app; /// Needed only for notification purposes.
  };

} }
