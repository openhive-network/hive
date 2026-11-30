#pragma once

#include <hive/chain/fork_database.hpp>

#include <string>

namespace hive { namespace chain {

  class database;

  /// What check_fork_block() found of a block
  struct fork_block_check_result
  {
    enum class verdict
    {
      /// its producer fits the branch: it is stored as any other block
      passed,
      /// the branch leaves our chain below the last irreversible block, or below the blocks and the state kept: it can
      /// never be switched to, so the block is not stored. That says nothing about whoever sent it
      unswitchable,
      /// its producer doesn't fit the branch: the branch is refused from this block on
      violates
    };

    verdict       result = verdict::passed;
    std::string   reason; ///< what didn't fit, unless passed
    /// unswitchable: the lowest stored block of the branch above where it leaves our chain, none if the block itself is
    /// (or the branch can't be followed down)
    block_id_type lowest_branch_block;
  };

  /// Witnesses taken, by their votes in the state, as those a schedule after the branch's first reshuffle may name;
  /// one more of a schedule group may be any other witness (the timeshare one)
  constexpr uint32_t FORK_BLOCK_TOP_VOTED_WITNESSES = 30;

  /**
   *  Checks the producer of @p block, whose parent @p parent is stored and is not the head @p state_head of the state
   *  of @p db, against that state and the blocks stored on the branch, before the block is stored.  The branch is the
   *  blocks from @p parent down to the fork point, the block of our chain it builds on.  With the state as it was at the
   *  fork point (the undo states keep it, the fork point being at least the last irreversible block):
   *  - the block's slot is after its parent's;
   *  - the key the block is signed with is the one its witness had at the fork point, or one a witness_update_operation
   *    (authorized by the witness account's active authority in the state) or a witness_set_properties_operation
   *    (signed with a key the witness had so far on the branch) set for it in a block of the branch;
   *  - up to the branch's first reshuffle (the first block number past the fork point that is a multiple of
   *    HIVE_MAX_WITNESSES), the block's witness is the one the schedule at the fork point has for its slot, as
   *    database::get_scheduled_witness() has it;
   *  - after it, in each group of HIVE_MAX_WITNESSES block numbers one schedule is in force: blocks of the group whose
   *    slots are at the same position of a full schedule name the same witness, and at other positions other witnesses;
   *    at most one of the group's witnesses is not among the FORK_BLOCK_TOP_VOTED_WITNESSES enabled witnesses with the
   *    most votes in the state (disabled ones above them counted as well).  With a schedule at the fork point shorter
   *    than HIVE_MAX_WITNESSES the positions are not compared: the branch's schedules may hold more witnesses.
   *  The block's transactions and the order a later schedule has are not checked: applying the block does that.
   *  Reads @p parent and its ancestors by their parent links only, so it may be called while the fork database is
   *  locked.
   */
  fork_block_check_result check_fork_block( const database& db, const full_block_type& block, const item_ptr& parent,
                                            const item_ptr& state_head );

} } // hive::chain
