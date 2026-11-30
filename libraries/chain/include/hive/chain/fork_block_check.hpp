#pragma once

#include <hive/chain/fork_database.hpp>

#include <hive/protocol/config.hpp>

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace hive { namespace chain {

  class database;

  /// What fork_block_checker::check() found of a block
  struct fork_block_check_result
  {
    enum class verdict
    {
      /// its producer fits the branch: it is stored as any other block
      passed,
      /// a rule that depends on the state, or only estimates what the branch's state is, doesn't let it pass: it is
      /// stored unchecked (fork_item::unchecked), under the bounds of the unchecked blocks, is no vote of its witness
      /// and is not relayed until a switch applies it.  That says nothing about whoever sent it
      unchecked,
      /// the branch leaves our chain below the last irreversible block, or below the blocks and the state kept: it can
      /// never be switched to, so the block is not stored. That says nothing about whoever sent it
      unswitchable,
      /// the block can't be valid on any branch from its fork point: no key is recovered from its producer signature,
      /// it names a witness the branch doesn't have, its slot is not after its parent's, or, in the first two schedule
      /// groups after the fork point, its slot is another witness's.  The branch is refused from this block on
      violates
    };

    verdict       result = verdict::passed;
    std::string   reason; ///< what didn't fit, unless passed
    /// unswitchable: the lowest stored block of the branch above where it leaves our chain, none if the block itself is
    /// (or the branch can't be followed down)
    block_id_type lowest_branch_block;
  };

  /// Witnesses taken, by their votes in the state at the fork point, as the elected ones; past the exactly checked
  /// schedule groups, the blocks of a group signed by other witnesses are at most as many as those signed by them
  constexpr uint32_t FORK_BLOCK_TOP_VOTED_WITNESSES = HIVE_MAX_VOTED_WITNESSES_HF17;

  /// Checked blocks of other branches than ours kept at one height at most; past it, a block that passes is stored
  /// unchecked (fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT bounds those)
  constexpr uint32_t MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT = 8;

  /// Branch summaries fork_block_checker keeps at most, before it forgets those at or below the last irreversible block
  constexpr size_t FORK_BLOCK_CHECK_CACHED_BLOCKS = 4096;

  /**
   *  Checks the producers of blocks of other branches than the one of the state's head, before they are stored,
   *  against the state at the fork point, where the branch leaves our chain, and the blocks of the branch.  The undo
   *  states keep the state at the fork point, which is at least the last irreversible block: for each block above it
   *  they hold the witness schedules (current and future), witness signing keys and account authorities as they were
   *  before that block changed them.  Keeps, for each stored block of such a branch it was asked about, where its
   *  branch leaves our chain and the signing keys and authorities the transactions of the branch up to it changed, so
   *  that a block is checked without walking its branch again.  Not thread safe: called by the block writer only.
   */
  class fork_block_checker
  {
  public:
    /**
     *  Checks the producer of @p block, whose parent @p parent is stored and is not the head @p state_head of the state
     *  of @p db.  @p stored_at_height are the linked blocks stored at the height of @p block.  In this order, with
     *  the state at the fork point F:
     *  - violates: no key is recovered from the producer signature, the producer name is longer than any account
     *    name, the slot is not after the parent's;
     *  - violates: up to the branch's first reshuffle R (the first block number above F that is a multiple of
     *    HIVE_MAX_WITNESSES) the witness is not the one the current schedule at F names for the block's slot; since
     *    HIVE_HARDFORK_1_26_FUTURE_WITNESS_SCHEDULE, for blocks R+1..R+HIVE_MAX_WITNESSES, the one the future schedule
     *    at F names.  The slot is the absolute slot of the block's timestamp (dynamic_global_property_object::
     *    current_aslot, which advances with the time on every chain alike), its position that slot modulo the
     *    schedule's length;
     *  - violates: the witness has no witness object at F and no witness_update_operation of the branch names it;
     *  - unchecked: past those groups, in the block's group of HIVE_MAX_WITNESSES block numbers (one schedule is in
     *    force in it), a block of the branch at the same position (modulo the length of the last schedule at F)
     *    names another witness, or one at another position the same witness; or the group is not carried by the
     *    FORK_BLOCK_TOP_VOTED_WITNESSES enabled witnesses with the most votes at F: its blocks up to this one signed
     *    by other witnesses are more than those of these witnesses signed with the key in force, and so are those of
     *    the group before, unless that one is an exactly checked group;
     *  - unchecked: the block is not signed with the key in force: the last key set for the witness on the branch
     *    below it, else its key at F.  A key is set by a witness_update_operation whose transaction meets the active
     *    authority the witness account had at F, or by a witness_set_properties_operation whose 'key' is the key in
     *    force then and signed the transaction, from the next block on, in the order of the branch.  A change counts
     *    only if its transaction can be applied in the block carrying it: not expired at the time of that block's
     *    parent (the head when it is applied) and within the expiration window then, its TaPoS block one of the
     *    branch or of our chain at or below F, and neither applied earlier on the branch nor known to the state at F.
     *    A change whose authority can't be followed (an operation of the branch may have set the owner or active
     *    authority of the witness account, or of an account in them) leaves the witness's key unknown;
     *  - unchecked: MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT checked blocks of @p stored_at_height that are not of our chain
     *    are stored, or one of them names the block's witness.
     *  Unswitchable without a state at F: the branch leaves our chain below the last irreversible block or below the
     *  blocks stored, or the undo states don't reach back to F.  The block's transactions are not checked otherwise:
     *  applying the block does that.  Reads @p parent and its ancestors by their parent links only, so it may be
     *  called while the fork database is locked.  Without @p state_head nothing is checked: unchecked.
     */
    fork_block_check_result check( const database& db, const full_block_type& block, const item_ptr& parent,
                                   const item_ptr& state_head, const std::vector< item_ptr >& stored_at_height );

    struct branch_block;

  private:
    /// The summary of the branch up to @p parent, which is not a block of our chain; nothing in it if the branch can't
    /// be followed down to our chain.  Without @p with_transactions, the transactions of blocks not summarized
    /// before are not read: only the fork point is told, and nothing is cached
    std::shared_ptr< const branch_block > summarize_branch( const database& db, const item_ptr& parent, bool with_transactions );
    /// Whether @p summary, kept from before, still tells the branch of its block: it leaves our chain where it did
    bool is_current( const database& db, const branch_block& summary ) const;
    /// The promotion rules past the exactly checked schedule groups (see check()) for @p block, on @p parent, of the
    /// branch leaving our chain at @p fork_point, whose summaries are kept; @p signed_with_key_in_force tells the block
    fork_block_check_result check_group( const database& db, const full_block_type& block, const item_ptr& parent,
                                         const branch_block& fork_point, bool signed_with_key_in_force );
    /// Forgets the summaries of blocks at or below the last irreversible block once there are too many
    void forget_old_summaries( uint32_t last_irreversible_block_num );
    /// The enabled witnesses with the most votes at the fork point @p fork_point_id, @p fork_point_num
    const std::set< account_name_type >& top_voted_at( const database& db, const block_id_type& fork_point_id,
                                                       uint32_t fork_point_num );

    std::map< block_id_type, std::shared_ptr< const branch_block > > _summaries;
    /// top_voted_at() of the last fork point asked about
    block_id_type                    _top_voted_fork_point;
    std::set< account_name_type >    _top_voted;
  };

} } // hive::chain
