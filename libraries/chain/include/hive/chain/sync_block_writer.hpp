#pragma once

#include <hive/chain/block_write_interface.hpp>

#include <hive/chain/fork_block_check.hpp>
#include <hive/chain/fork_db_block_reader.hpp>
#include <hive/chain/fork_database.hpp>

#include <hive/chain/database.hpp>
#include <appbase/application.hpp>

#include <mutex>
#include <optional>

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
    /// Takes a block kept unchecked, as it didn't link, once it is checked
    using block_release_t = std::function< void ( const std::shared_ptr< full_block_type >& full_block ) >;

    /**
     * Sets what each block kept unchecked (fork_item::unchecked), as it didn't link, is handed to once it is checked,
     * other than the pushed block: once the push in which it linked and passed fork_block_checker::check() is done, if
     * it is still stored then.  Each block is handed over once.  Called on the writer thread; it must not block.  Thread safe
     */
    void set_block_release_callback( block_release_t release );

    /**
     * @brief The part of push_block() that the state with the pending transactions decides as the state of the head
     *        block would: called before push_block(), it handles a block that doesn't change the state, so that the
     *        pending transactions needn't be taken out and applied again.  That is a block on the head whose producer
     *        signature doesn't match, refused as push_block() refuses it, a block that doesn't link, kept unchecked,
     *        and a block on another branch that push_block() would refuse (fork_block_checker::check()), or would keep
     *        unchecked when it is not above the head and builds no stored branch.  A block of another branch it checks
     *        and leaves to push_block() is not checked again there.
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
     *        quietly, left to fail when applied otherwise (without skip_witness_signature only).  A block on another
     *        branch is checked before it is stored (fork_block_checker::check()), with skip_witness_signature (below
     *        the last checkpoint) as well: one that passes is stored as any block; one a rule that depends on the
     *        state doesn't let pass is stored unchecked, under the bounds of the unchecked blocks
     *        (block_flow_control::on_fork_unchecked() unless a switch applies it); one that can't be valid on its
     *        branch is refused (block_flow_control::on_fork_producer_refuse()), and so is every block built on it
     *        (fork_database::refuse_branch()); one whose branch can't be switched to is refused
     *        (block_flow_control::on_fork_refuse()).  A block that doesn't link is kept unchecked
     *        (fork_database::push_block(), block_flow_control::on_fork_unchecked()) until it links, and checked then
     *        as a block on another branch, whoever sent it: stored checked, kept unchecked, or removed with every block
     *        built on it.  A block linked by the pushed one that builds on the head once its parent is applied and
     *        doesn't match is removed with the blocks built on it, without an exception (without
     *        skip_witness_signature only).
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
     *         at a block other than the pushed block, unless the pushed block was applied below it and stays applied:
     *         true then. True if the switch was made; a switch that failed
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
    /// fork_block_checker::check() of @p full_block, whose parent @p parent is stored and is not the state head, against
    /// the blocks stored at its height; the result of the last call is taken once more for the same block on the same
    /// head
    fork_block_check_result check_fork_block( const full_block_type& full_block, const item_ptr& parent,
                                              const block_id_type& state_head_block_id );
    /// Logs, once per height, that @p full_block of another branch is not stored, or stored unchecked, for the reason
    /// @p check gives
    void log_refused_fork_block( const full_block_type& full_block, const fork_block_check_result& check );
    /// Refuses @p full_block, which failed @p check: no block is stored on it (fork_database::refuse_branch())
    void refuse_fork_block( const full_block_type& full_block, const fork_block_check_result& check,
                            const block_flow_control& block_ctrl );
    /// Logs, once per height, that @p full_block, built on the head, is not applied: its producer signature doesn't match
    void log_refused_block( const full_block_type& full_block );
    /// Stores @p full_block in the fork database (see fork_database::push_block()), checked with @p of_other_witness
    /// unless @p unchecked, then held if @p held; nothing if it was dropped. With @p linked_blocks, an unchecked block
    /// stored before that links now is checked (fork_block_checker::check()) as it links, stored as the check decides,
    /// and added to @p linked_blocks if it passed
    item_ptr store_in_fork_db( const std::shared_ptr<full_block_type>& full_block, const block_flow_control& block_ctrl,
                               bool unchecked, bool of_other_witness, bool held, const block_id_type& state_head_block_id,
                               std::vector< item_ptr >* linked_blocks );
    /// Refuses the switch to the branch of @p new_head_block_id, making the original head the head again
    bool refuse_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
                        const block_id_type& first_block_id, const block_id_type& original_head_block_id,
                        const std::string& reason );
    /// Logs, once per height of @p new_head_block_num, that the switch to that branch is refused for @p reason
    void log_refused_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num, const std::string& reason );
    /// Refuses @p full_block (block_flow_control::on_fork_refuse()), and so every block built on it
    /// (fork_database::refuse_branch()), if it builds on a block discarded as one that can't be applied
    /// (fork_database::is_discarded_block()); true if it did
    bool refuse_block_on_discarded_block( const full_block_type& full_block, const block_flow_control& block_ctrl );
    /// Clears the unchecked mark of the stored blocks @p blocks that a check of a block built on them let pass
    /// (fork_block_check_result::promoted_blocks), the nearest first, each if the checked blocks stored at its height
    /// leave room for it as it is marked (place_promoted_fork_block()), adding those it cleared to @p released, to be
    /// handed over
    void promote_blocks( const std::vector< fork_block_check_result::promoted_block >& blocks,
                         std::vector< item_ptr >& released );
    /// Sets anew, after our chain changed above block @p common_block_num, which checked blocks of other branches are
    /// of witnesses outside the top voted ones at their fork points, and holds those past the bounds of the checked
    /// blocks at their heights (fork_block_checker::refresh_kinds())
    void refresh_fork_block_kinds( uint32_t common_block_num );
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
    uint32_t              _last_refused_fork_block_num = 0; /// so a refused block of another branch is logged once per height
    uint32_t              _last_collision_block_num = 0; /// so a block number collision is logged once per height
    fork_block_checker    _fork_block_checker;
    /// the last check_fork_block(): of the block, on the state head, its result
    struct last_fork_block_check
    {
      block_id_type           block_id;
      block_id_type           state_head_block_id;
      fork_block_check_result result;
    };
    std::optional< last_fork_block_check > _last_fork_block_check;
    std::mutex            _block_release_mutex;
    block_release_t       _block_release;
    database&             _db; /// Needed only for notification purposes.
    application&          _app; /// Needed only for notification purposes.
  };

} }
