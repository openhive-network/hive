#pragma once

#include <hive/chain/fork_database.hpp>

#include <hive/protocol/config.hpp>

#include <functional>
#include <list>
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
    /// passed: its witness is not one of the top voted witnesses at the fork point, so it is stored with
    /// fork_item::of_other_witness
    bool          of_other_witness = false;
    /// unchecked: by the last rule of fork_block_checker::check() alone, as the checked blocks of its kind stored at its
    /// height are at their bound (not as another one there names its witness); it passes every other one. Stored so,
    /// it is fork_item::held
    bool          held_at_height = false;

    /// A block that passes with another one (see promoted_blocks)
    struct promoted_block
    {
      block_id_type id;
      bool          of_other_witness = false; ///< as fork_block_check_result::of_other_witness tells it of that block
    };
    /// passed: the blocks below it, stored unchecked, that pass now (see fork_block_checker::check()), the nearest
    /// first: to be marked checked with it, if the checked blocks stored at their heights then leave room for them
    /// (see place_promoted_fork_block())
    std::vector< promoted_block > promoted_blocks;
  };

  /// The linked blocks stored at a height
  using stored_blocks_at_height = std::function< std::vector< item_ptr >( uint32_t height ) >;

  /// Witnesses taken, by their votes in the state at the fork point, as the elected ones; past the exactly checked
  /// schedule groups, the blocks of a group signed by other witnesses are at most as many as those signed by them
  constexpr uint32_t FORK_BLOCK_TOP_VOTED_WITNESSES = HIVE_MAX_VOTED_WITNESSES_HF17;

  /// Checked blocks of other branches than ours kept at one height at most, apart from those of
  /// MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT; past it, a block of a top voted witness that passes is
  /// stored unchecked (fork_database::MAX_UNCHECKED_BLOCKS_PER_HEIGHT bounds those)
  constexpr uint32_t MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT = 8;

  /// Checked blocks of other branches than ours whose witnesses are not top voted at their fork points
  /// (fork_item::of_other_witness) kept at one height at most: an honest branch has one such block in a round of the
  /// schedule.  Past it, such a block that passes is stored unchecked; they leave MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT to
  /// the blocks of top voted witnesses
  constexpr uint32_t MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT = 1;

  /**
   *  Whether the stored unchecked block @p item, which a check let pass as a block of a witness outside the top voted
   *  ones if @p of_other_witness (fork_block_check_result::promoted_blocks), may be marked checked among @p
   *  stored_at_height, the linked blocks at its height as they are when it is marked: the last rule of
   *  fork_block_checker::check() lets it pass.  Failing that, a block of a witness outside the top voted ones that is
   *  backed (@p backing, fork_database::backing_unlocked(): a checked block of a top voted witness builds on it, through
   *  any blocks) takes the place of a checked block of that kind of another branch at its height that is backed less
   *  deep, the one backed least: that block is fork_database::promotion::displaced, to be kept unchecked and held.  A
   *  checked block of a witness outside the top voted ones backs nothing.  The blocks of top voted witnesses keep their
   *  MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT places as they are taken
   */
  fork_database::promotion place_promoted_fork_block( const database& db, const item_ptr& item, bool of_other_witness,
                                                      const std::vector< item_ptr >& stored_at_height,
                                                      const std::function< uint32_t( const item_ptr& ) >& backing );

  /// Bytes the branch summaries fork_block_checker keeps take at most (see fork_block_checker::cached_bytes()); past it,
  /// the summaries used least recently are forgotten first
  constexpr size_t FORK_BLOCK_CHECK_CACHED_BYTES = 64 * 1024 * 1024;

  /// Operations that change a signing key or may change an authority read with their transactions of one block at most;
  /// of a block with more, or larger than the maximum block size in force for it as far as it is known, only the
  /// operations that change a signing key are read (if they are not more), and the authorities the others may set are
  /// taken as changed (see fork_block_checker::check())
  constexpr uint32_t FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK = 256;

  /// Such operations read with their transactions of one branch at most; of the block that would go beyond it, only the
  /// operations that change a signing key are read, and those read so of one branch are bounded by it apart
  constexpr uint32_t FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BRANCH = 16384;

  /// Fork points whose top voted witnesses (FORK_BLOCK_TOP_VOTED_WITNESSES) fork_block_checker keeps, the one used
  /// least recently forgotten first
  constexpr size_t FORK_BLOCK_CHECK_CACHED_FORK_POINTS = 8;

  /// What fork_block_checker did so far, as far as its cost goes
  struct fork_block_check_stats
  {
    /// blocks whose summary was made, their transactions read as far as the bounds let
    uint64_t summarized_blocks = 0;
    /// times the top voted witnesses at a fork point were computed
    uint64_t top_voted_computations = 0;
    /// transactions read from the undo states into the index of transactions removed since a fork point
    uint64_t removed_transactions_read = 0;
  };

  /**
   *  Checks the producers of blocks of other branches than the one of the state's head, before they are stored,
   *  against the state at the fork point, where the branch leaves our chain, and the blocks of the branch.  The undo
   *  states keep the state at the fork point, which is at least the last irreversible block: for each block above it
   *  they hold the witness schedules (current and future), witness signing keys, account authorities and hardforks as
   *  they were before that block changed them.  Keeps, for each stored block of such a branch it was asked about, where
   *  its branch leaves our chain, what the block changed of the signing keys and authorities (the summary of the block
   *  below that changed any is kept with it) and the counts of its schedule group, so that a block is checked without
   *  walking its branch again; within FORK_BLOCK_CHECK_CACHED_BYTES.  Not thread safe: called by the block writer only.
   */
  class fork_block_checker
  {
  public:
    /// Keeping summaries of @p cached_bytes at most
    explicit fork_block_checker( size_t cached_bytes = FORK_BLOCK_CHECK_CACHED_BYTES );
    ~fork_block_checker();

    /**
     *  Checks the producer of @p block, whose parent @p parent is stored and is not the head @p state_head of the state
     *  of @p db.  @p stored_at tells the linked blocks stored at a height.  In this order, with
     *  the state at the fork point F:
     *  - violates: no key is recovered from the producer signature, the producer name is longer than any account
     *    name, the slot is not after the parent's;
     *  - violates: up to the branch's first reshuffle R (the first block number above F that is a multiple of
     *    HIVE_MAX_WITNESSES) the witness is not the one the current schedule at F names for the block's slot; if
     *    HIVE_HARDFORK_1_26_FUTURE_WITNESS_SCHEDULE is in force at F, for blocks R+1..R+HIVE_MAX_WITNESSES, the one the
     *    future schedule at F names.  The slot is the absolute slot of the block's timestamp (dynamic_global_property_
     *    object::current_aslot, which advances with the time on every chain alike), its position that slot modulo the
     *    schedule's length;
     *  - unchecked: past those groups, in the block's group of HIVE_MAX_WITNESSES block numbers (one schedule is in
     *    force in it), a block of the branch at the same position (modulo the length of the last schedule at F) names
     *    another witness, or one at another position the same witness; or the blocks of the group up to this one
     *    signed by witnesses other than the FORK_BLOCK_TOP_VOTED_WITNESSES enabled witnesses with the most votes at F
     *    are more than those of these witnesses.  Told from the block headers alone, before the branch's transactions
     *    are read;
     *  - unchecked: the block is larger than the maximum block size in force for it as far as it is known: the one at
     *    F up to R, which may change it, HIVE_MAX_BLOCK_SIZE past it;
     *  - violates: the witness has no witness object at F and no operation of the branch made it one; unchecked
     *    instead if an operation of the branch that changes a signing key names it (read or not, applicable or not);
     *  - unchecked: the block is not signed with the key in force: the last key set for the
     *    witness on the branch below it, else its key at F.  A key is set by a witness_update_operation whose
     *    transaction meets the active authority the witness account had at F, or by a witness_set_properties_operation
     *    whose 'key' is the key in force then and signed the transaction, from the next block on, in the order of the
     *    branch.  A change counts only if its transaction can be applied in the block carrying it: not expired at the
     *    time of that block's parent (the head when it is applied) and within the expiration window then, its TaPoS
     *    block one of the branch or of our chain at or below F, and neither applied earlier on the branch nor known to
     *    the state at F.  The hardforks are those in force at F.  A change whose authority can't be followed (an
     *    operation of the branch may have set the owner or active authority of the witness account, or of an account
     *    in them) leaves the witness's key unknown.  The operations that change a signing key or may change an
     *    authority are read with their transactions up to FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BLOCK of a block and
     *    FORK_BLOCK_MAX_KEY_OPERATIONS_PER_BRANCH of the branch; of a block past them, or too large, only those that
     *    change a signing key, if they fit the bounds (those read so counted apart), and the authorities the others
     *    may set count as changed,
     *    whatever their transactions; of a block whose key changes don't fit either, the keys its operations name
     *    are unknown from it on as well;
     *  - unchecked: past the exactly checked groups, the blocks of the group up to this one signed by witnesses other
     *    than the top voted ones are more than those of the top voted ones signed with the key in force.  Only the
     *    group's own blocks count;
     *  - unchecked: of the checked blocks stored at its height that are not of our chain, one names the block's
     *    witness, or, if that witness is one of the top voted ones, MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT are of top
     *    voted witnesses, else MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT are of other witnesses (each as
     *    it was checked: fork_item::of_other_witness).  The top voted witnesses are those at F in every group.
     *  A block that passes past the exactly checked groups names the blocks below it in its group that are stored
     *  unchecked, signed with the key in force, that fit the group's order with each other block of the group, and
     *  that the last rule lets pass at their heights (fork_block_check_result::promoted_blocks): the group's own
     *  blocks carry them now, as the group's first blocks may all be of other witnesses in an honest group.  A block
     *  of a top voted witness that passes names as well those of them the last rule holds, and, below its group (or
     *  below it, in the exactly checked groups), past the checked blocks of other witnesses, the stored unchecked
     *  blocks down from it that the last rule alone holds (fork_block_check_result::held_at_height) or that pass now,
     *  up to the first that neither does or a checked block of a top voted witness: it builds on them, so they may
     *  take the places of blocks no such block builds on (see place_promoted_fork_block()).
     *  Unswitchable without a state at F: the branch leaves our chain below the last irreversible block or below the
     *  blocks stored, or the undo states don't reach back to F.  The block's transactions are not checked otherwise:
     *  applying the block does that.  Reads @p parent and its ancestors by their parent links only, so it may be
     *  called while the fork database is locked.  Without @p state_head nothing is checked: unchecked.
     */
    fork_block_check_result check( const database& db, const full_block_type& block, const item_ptr& parent,
                                   const item_ptr& state_head, const stored_blocks_at_height& stored_at );

    /**
     *  After our chain changed above block @p common_block_num, sets anew which of the checked blocks of other branches
     *  above it are of witnesses outside the top voted ones at the fork points where their branches leave our chain
     *  now (fork_item::of_other_witness), as check() would find: @p set_of_other_witness is called with each block
     *  whose kind changes. @p stored_at tells the linked blocks stored at a height. A block whose branch can't be
     *  followed down to our chain, or whose fork point's state is not kept, keeps its kind. Then, as the blocks of the
     *  chain switched away from count as blocks of other branches, the checked blocks of other branches at each such
     *  height past MAX_CHECKED_FORK_BLOCKS_PER_HEIGHT of top voted witnesses, or past
     *  MAX_CHECKED_FORK_BLOCKS_OF_OTHER_WITNESSES_PER_HEIGHT of other witnesses, are held (@p hold,
     *  fork_database::hold()): of each kind those backed deepest (@p backing, fork_database::backing_unlocked()) stay
     *  checked, of equal backing those stored first
     */
    void refresh_kinds( const database& db, uint32_t common_block_num, const stored_blocks_at_height& stored_at,
                        const std::function< void( const item_ptr&, bool ) >& set_of_other_witness,
                        const std::function< uint32_t( const item_ptr& ) >& backing,
                        const std::function< void( const item_ptr& ) >& hold );

    /// The bytes the kept summaries take, with those of blocks below them that they keep
    size_t cached_bytes() const;
    const fork_block_check_stats& get_stats() const { return _stats; }

    struct branch_block;
    struct fork_point;
    struct removed_transactions;

  private:
    /// check(), naming the blocks it lets pass with @p block only if @p with_promotions
    fork_block_check_result check_block( const database& db, const full_block_type& block, const item_ptr& parent,
                                         const item_ptr& state_head, const stored_blocks_at_height& stored_at,
                                         bool with_promotions );
    /// The summary of the branch up to @p parent, which is not a block of our chain; nothing in it if the branch can't
    /// be followed down to our chain.  Without @p at_fork_point, the transactions of blocks not summarized before are
    /// not read: only the fork point is told, and nothing is cached
    std::shared_ptr< const branch_block > summarize_branch( const database& db, const item_ptr& parent,
                                                            const fork_point* at_fork_point );
    /// Whether @p summary, kept from before, still tells the branch of its block: it leaves our chain where it did
    bool is_current( const database& db, const branch_block& summary ) const;
    /// The kept summary of the block @p id, marked as used last; nullptr if none is kept
    std::shared_ptr< const branch_block > find_summary( const block_id_type& id );
    /// Keeps @p summary of the block @p id, then forgets the summaries used least recently while they take too much
    void keep_summary( const block_id_type& id, std::shared_ptr< const branch_block > summary );
    /// The enabled witnesses with the most votes at the fork point @p fork_point_id, @p fork_point_num
    const std::set< account_name_type >& top_voted_at( const database& db, const block_id_type& fork_point_id,
                                                       uint32_t fork_point_num );

    struct kept_summary
    {
      std::shared_ptr< const branch_block > summary;
      std::list< block_id_type >::iterator  use; ///< in _summary_use
    };

    const size_t                                 _max_cached_bytes;
    /// the bytes the summaries that exist take, shared with them (see branch_block)
    std::shared_ptr< size_t >                    _summary_bytes;
    std::map< block_id_type, kept_summary >      _summaries;
    /// the blocks of _summaries, the one whose summary was used least recently first
    std::list< block_id_type >                   _summary_use;
    /// top_voted_at() of the fork points asked about last, the one asked about last first
    std::list< std::pair< block_id_type, std::set< account_name_type > > > _top_voted;
    std::unique_ptr< removed_transactions >      _removed_transactions;
    fork_block_check_stats                       _stats;
  };

} } // hive::chain
