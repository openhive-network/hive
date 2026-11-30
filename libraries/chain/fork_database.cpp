#include <hive/chain/fork_database.hpp>

#include <hive/chain/database_exceptions.hpp>
#include <hive/protocol/config.hpp>
#include <boost/range/algorithm/reverse.hpp>
#include <boost/range/adaptor/reversed.hpp>

#include <algorithm>

namespace hive { namespace chain {

fork_database::fork_database()
{
}
void fork_database::reset()
{
  with_write_lock( [&]() {
    _head.reset();
    _index.clear();
    _unlinked_index.clear();
    _discarded_block_ids.clear();
    _discarded_block_id_set.clear();
  });
}

void fork_database::pop_block()
{
  with_write_lock( [&]() {
    FC_ASSERT( _head, "cannot pop an empty fork database" );
    auto prev = _head->prev.lock();
    FC_ASSERT( prev, "popping head block would leave fork DB empty" );
    _head = prev;
  });
}

void fork_database::start_block(const std::shared_ptr<full_block_type>& full_block)
{
  auto item = std::make_shared<fork_item>(full_block);
  with_write_lock([&]() {
    _index.insert(item);
    _head = item;
  });
}

/**
  * Pushes the block into the fork database and caches it if it doesn't link
  */
shared_ptr<fork_item> fork_database::push_block(const std::shared_ptr<full_block_type>& full_block, bool unchecked,
                                                const link_check_type& link_check, bool of_other_witness, bool held)
{
  // A block whose producer name is longer than any account name can never be applied.  Refuse it before it is
  // stored, linked or not: the walks over stored blocks (get_last_block_generated_by_each_witness() and the
  // block number collision log of sync_block_writer) read that name as an account name.
  const size_t witness_name_length = full_block->get_block_header().witness.size();
  HIVE_ASSERT(witness_name_length <= HIVE_MAX_ACCOUNT_NAME_LENGTH, block_validate_exception,
              "Block producer name is ${witness_name_length} bytes long, longer than any account name",
              (witness_name_length)("block_num", full_block->get_block_num())("block_id", full_block->get_block_id()));

  auto item = std::make_shared<fork_item>(full_block);
  item->unchecked = unchecked;
  item->release_pending = unchecked;
  item->of_other_witness = !unchecked && of_other_witness;
  item->held = unchecked && held;
  return with_write_lock([&]() {
    item->stored_order = _next_stored_order++;
    try 
    {
      if (!_push_block(item, link_check))
        return item_ptr();
    }
    catch (const unlinkable_block_exception&)
    {
      // this was originally logged at warning level, since in the past it typically happened when you were seeing
      // blocks from other forks, or when your node missed a block (received blocks 10, 11, 13,  block 13 would be
      // unlinkable).  While the code was designed to handle both of those cases, it might be nice for the node
      // operator to know if they started happening a lot.  But with the introduction of nodes that don't keep
      // full block logs, this will also be triggered in a more common situation.  If we're in the process of
      // syncing, and some of our peers have truncated block logs so they can't currently send us sync blocks, they
      // will instead give us current blocks as they're generated, one every three seconds.  Since we're syncing,
      // these blocks are from our future and are expected to be unlinkable.  This is harmless, and would flood
      // the logs with warnings if left at the wlog() level
      // A different solution to the problem would have been to modify the p2p layer to avoid fetching these future
      // blocks in the first place; that would slightly reduce network usage in this case, but would need more
      // careful analysis to be sure we didn't break something in the process.
      dlog("Pushing block to fork database that failed to link: ${id}, ${num}", ("id", item->get_block_id())("num", item->get_block_num()));
      dlog("Head: ${num}, ${id}", ("num", _head->get_block_num())("id", _head->get_block_id()));
      _unlinked_index.insert(item);
      throw;
    }
    return _head;
  });
}

template< typename Iterator >
bool fork_database::remove_unchecked_block(fork_multi_index_type& index, Iterator begin, Iterator end, const item_ptr& item)
{
  // The parent of @p item, which is about to be built on, and the head stay, with their unchecked ancestors.
  std::unordered_set<block_id_type, block_id_hash> kept;
  const auto keep_with_unchecked_ancestors = [&](block_id_type id) {
    const auto& by_id = index.get<block_id>();
    for (auto itr = by_id.find(id); itr != by_id.end() && (*itr)->unchecked && kept.insert(id).second; itr = by_id.find(id))
      id = (*itr)->previous_id();
  };
  keep_with_unchecked_ancestors(item->previous_id());
  if (_head)
    keep_with_unchecked_ancestors(_head->get_block_id());
  // Of the linked blocks, those backed (see backing_unlocked()) stay, and those held or built on by a held block go
  // only when no other one can. A block's children are higher, so one walk down from the highest block to the lowest
  // of [ begin, end ), which is ordered by height, tells them all. The blocks that don't link yet are all unchecked,
  // none backed or held.
  std::unordered_set<block_id_type, block_id_hash> backed;
  std::unordered_set<block_id_type, block_id_hash> held;
  if (&index == &_index && begin != end)
  {
    const uint32_t lowest = (*begin)->get_block_num();
    const auto& by_num = _index.get<block_num>();
    const auto& children = _index.get<by_previous>();
    for (auto itr = by_num.rbegin(); itr != by_num.rend() && (*itr)->get_block_num() >= lowest; ++itr)
    {
      const block_id_type& id = (*itr)->get_block_id();
      bool is_backed = false;
      bool is_held = (*itr)->unchecked && (*itr)->held;
      for (auto [ child, child_end ] = children.equal_range(id); child != child_end; ++child)
      {
        const block_id_type& child_id = (*child)->get_block_id();
        is_backed = is_backed || (!(*child)->unchecked && !(*child)->of_other_witness) || backed.count(child_id) != 0;
        is_held = is_held || held.count(child_id) != 0;
      }
      if (is_backed)
        backed.insert(id);
      if (is_held)
        held.insert(id);
    }
  }
  // the block removed is the one stored first among those neither backed nor held, then among the held ones
  auto removed = end;
  bool removed_held = false;
  for (auto itr = begin; itr != end; ++itr)
  {
    const block_id_type& id = (*itr)->get_block_id();
    if (kept.count(id) != 0 || backed.count(id) != 0)
      continue;
    const bool is_held = held.count(id) != 0;
    if (removed == end || (removed_held && !is_held) ||
        (removed_held == is_held && (*itr)->stored_order < (*removed)->stored_order))
    {
      removed = itr;
      removed_held = is_held;
    }
  }
  if (removed == end)
    return false;
  const block_id_type removed_id = (*removed)->get_block_id();
  dlog("Removing unchecked block ${id} (#${num}), with the blocks built on it, to make room for unchecked block ${new_id} (#${new_num})",
       ("id", removed_id)("num", (*removed)->get_block_num())("new_id", item->get_block_id())("new_num", item->get_block_num()));
  remove_branch(removed_id, false);
  return true;
}

bool fork_database::make_room_for_unchecked_block(fork_multi_index_type& index, const item_ptr& item)
{
  const uint32_t block_num = item->get_block_num();
  if (_head && block_num > _head->get_block_num() + MAX_UNCHECKED_BLOCK_HEIGHT_ABOVE_HEAD)
    return false;
  auto& unchecked_idx = index.get<by_unchecked_block_num>();
  if (unchecked_idx.count(block_num) >= MAX_UNCHECKED_BLOCKS_PER_HEIGHT)
  {
    const auto [ begin, end ] = unchecked_idx.equal_range(block_num);
    if (!remove_unchecked_block(index, begin, end, item))
      return false;
  }
  // checked blocks are at 0, so this walks the unchecked blocks only
  if (static_cast<uint32_t>(std::distance(unchecked_idx.upper_bound(0), unchecked_idx.end())) >= MAX_UNCHECKED_BLOCKS)
    return remove_unchecked_block(index, unchecked_idx.upper_bound(0), unchecked_idx.end(), item);
  return true;
}

bool fork_database::_push_block(const item_ptr& item, const link_check_type& link_check)
{
  if (_head) // make sure the block is within the range that we are caching
  {
    // A block below our cache window is most likely an honest block from a peer that is a little
    // behind us (e.g. it was briefly disconnected, or is relaying a soon-to-be-orphaned fork branch).
    // With one-block irreversibility the window is typically only a couple of blocks deep, so this
    // is easy to hit during any network hiccup.  Throw unlinkable_block_exception so the p2p layer
    // treats it like any other block it can't attach (triggering fork reconciliation via sync)
    // instead of treating the peer as if it had sent an invalid block and disconnecting it -- that
    // punitive reaction turned a routine micro-fork into a network-wide disconnect storm on 2026-07-09.
    HIVE_ASSERT(item->get_block_num() > std::max<int64_t>(0, int64_t(_head->get_block_num()) - _max_size),
                unlinkable_block_exception,
                "attempting to push a block that is too old",
                ("item->num", item->get_block_num())("head", _head->get_block_num())("max_size", _max_size));
  }
  //if we can't link the new item all the way back to genesis block,
  // throw an unlinkable block exception
  if (_head && item->previous_id() != block_id_type())
  {
    auto& index = _index.get<block_id>();
    auto itr = index.find(item->previous_id());
    if (itr == index.end() && item->unchecked && !make_room_for_unchecked_block(_unlinked_index, item))
      return false;
    HIVE_ASSERT(itr != index.end(), unlinkable_block_exception, "block does not link to known chain");
    FC_ASSERT(!(*itr)->invalid);
    item->prev = *itr;
  }
  if (item->unchecked && link_check && item->prev.lock())
  {
    const link_check_result check = link_check(item);
    if (check == link_check_result::refused)
    {
      remove_branch(item->get_block_id(), true);
      return false;
    }
    // not indexed yet
    if (check == link_check_result::checked)
      item->unchecked = false;
  }
  if (item->unchecked && !make_room_for_unchecked_block(_index, item))
    return false;
  
  _index.insert(item);
  // stored again, so what builds on it may be stored too
  if (_discarded_block_id_set.erase(item->get_block_id()))
    _discarded_block_ids.erase(std::find(_discarded_block_ids.begin(), _discarded_block_ids.end(), item->get_block_id()));
  // if we don't have a head block or this is the next block or on a longer fork than our head block
  //   make this the new head block
  if (!_head || item->get_block_num() > _head->get_block_num())
    _head = item;

  _push_next(item, link_check); // check for any unlinked blocks that can now be linked to our fork
  return true;
}

shared_ptr<fork_item> fork_database::head()const 
{
  return with_read_lock( [&]() { return _head; } );
}

shared_ptr<fork_item> fork_database::head_unlocked()const
{
  return _head;
}

uint32_t fork_database::get_oldest_block_num_unlocked()const
{
  auto const& block_num_idx = _index.get<block_num>();
  return (*block_num_idx.begin())->get_block_num();
}

/**
  *  Iterate through the unlinked cache and insert anything that
  *  links to the newly inserted item.  This will start a recursive
  *  set of calls performing a depth-first insertion of pending blocks as
  *  _push_next(..) calls _push_block(...) which will in turn call _push_next
  */
void fork_database::_push_next( const item_ptr& new_item, const link_check_type& link_check )
{
    auto& prev_idx = _unlinked_index.get<by_previous>();

    auto itr = prev_idx.find( new_item->get_block_id() );
    while( itr != prev_idx.end() )
    {
      auto tmp = *itr;
      prev_idx.erase( itr );
      try
      {
        _push_block( tmp, link_check );
      }
      catch(const fc::assert_exception& e)
      {
        //swallow invalid block exception so we can process other unlinked blocks
        wdump((e.to_detail_string()));
      }

      itr = prev_idx.find( new_item->get_block_id() );
    }
}

void fork_database::set_max_size( uint32_t s )
{
  with_write_lock( [&]() {
    _max_size = s;
    if( !_head ) return;
    //wlog("set_max_size(${s}), head is ${head}, erasing <= ${thresh}", (s)("head", _head->num)("thresh", _head->num - s));
  
    { /// index
      auto& by_num_idx = _index.get<block_num>();
      auto itr = by_num_idx.begin();
      while( itr != by_num_idx.end() )
      {
        if( (*itr)->get_block_num() <= std::max(int64_t(0),int64_t(_head->get_block_num()) - _max_size) )
          by_num_idx.erase(itr);
        else
          break;
        itr = by_num_idx.begin();
      }
    }
    { /// unlinked_index
      auto& by_num_idx = _unlinked_index.get<block_num>();
      auto itr = by_num_idx.begin();
      while( itr != by_num_idx.end() )
      {
        if( (*itr)->get_block_num() <= std::max(int64_t(0),int64_t(_head->get_block_num()) - _max_size) )
          by_num_idx.erase(itr);
        else
          break;
        itr = by_num_idx.begin();
      }
    }
  });
}

bool fork_database::is_known_block(const block_id_type& id)const
{
  return with_read_lock( [&]() {
    auto& index = _index.get<block_id>();
    auto itr = index.find(id);
    if( itr != index.end() )
      return true;
    auto& unlinked_index = _unlinked_index.get<block_id>();
    auto unlinked_itr = unlinked_index.find(id);
    return unlinked_itr != unlinked_index.end();
  });
}

bool fork_database::is_unchecked_block(const block_id_type& id)const
{
  return with_read_lock( [&]() {
    const item_ptr item = fetch_block_unlocked(id);
    return item && item->unchecked;
  });
}

bool fork_database::mark_checked(const block_id_type& id, bool of_other_witness)
{
  return with_write_lock( [&]() {
    auto& index = _index.get<block_id>();
    auto itr = index.find(id);
    if (itr == index.end() || !(*itr)->unchecked)
      return false;
    index.modify(itr, [&](item_ptr& item) {
      item->unchecked = false;
      item->held = false;
      item->of_other_witness = of_other_witness;
    });
    return true;
  });
}

bool fork_database::promote(const block_id_type& id, bool of_other_witness, const promotion_check_type& check)
{
  return with_write_lock( [&]() {
    auto& index = _index.get<block_id>();
    auto itr = index.find(id);
    if (itr == index.end() || !(*itr)->unchecked)
      return false;
    const promotion decision = check(*itr);
    if (!decision.admitted)
      return false;
    index.modify(itr, [&](item_ptr& item) {
      item->unchecked = false;
      item->held = false;
      item->of_other_witness = of_other_witness;
    });
    if (decision.displaced)
    {
      auto displaced = index.find(decision.displaced->get_block_id());
      if (displaced != index.end())
        index.modify(displaced, [](item_ptr& item) {
          item->unchecked = true;
          item->held = true;
        });
    }
    return true;
  });
}

uint32_t fork_database::backing_unlocked(const block_id_type& id) const
{
  const auto& children = _index.get<by_previous>();
  uint32_t backing = 0;
  std::vector<block_id_type> to_visit{ id };
  while (!to_visit.empty())
  {
    const block_id_type parent = to_visit.back();
    to_visit.pop_back();
    for (auto [ itr, end ] = children.equal_range(parent); itr != end; ++itr)
    {
      if (!(*itr)->unchecked && !(*itr)->of_other_witness)
        backing = std::max(backing, (*itr)->get_block_num());
      to_visit.push_back((*itr)->get_block_id());
    }
  }
  return backing;
}

bool fork_database::hold(const block_id_type& id)
{
  return with_write_lock( [&]() {
    auto& index = _index.get<block_id>();
    auto itr = index.find(id);
    if (itr == index.end() || (*itr)->unchecked)
      return false;
    index.modify(itr, [](item_ptr& item) {
      item->unchecked = true;
      item->held = true;
    });
    return true;
  });
}

void fork_database::set_of_other_witness(const block_id_type& id, bool of_other_witness)
{
  with_write_lock( [&]() {
    const item_ptr item = fetch_block_unlocked(id, true);
    // not a key of any index
    if (item && !item->unchecked)
      item->of_other_witness = of_other_witness;
  });
}

bool fork_database::mark_released(const block_id_type& id)
{
  return with_write_lock( [&]() {
    const item_ptr item = fetch_block_unlocked(id, true);
    // one marked unchecked again after it was stored checked is not relayed
    if (!item || !item->release_pending || item->unchecked)
      return false;
    // not a key of any index
    item->release_pending = false;
    return true;
  });
}

bool fork_database::is_discarded_block(const block_id_type& id)const
{
  return with_read_lock( [&]() {
    return _discarded_block_id_set.find(id) != _discarded_block_id_set.end();
  });
}

void fork_database::refuse_branch(const block_id_type& id)
{
  with_write_lock( [&]() { remove_branch(id, true); } );
}

void fork_database::remember_discarded_block(const block_id_type& id)
{
  if (!_discarded_block_id_set.insert(id).second)
    return;
  _discarded_block_ids.push_back(id);
  if (_discarded_block_ids.size() > MAX_DISCARDED_BLOCK_IDS)
  {
    _discarded_block_id_set.erase(_discarded_block_ids.front());
    _discarded_block_ids.pop_front();
  }
}

bool fork_database::has_unlinked_child(const block_id_type& id)const
{
  return with_read_lock( [&]() {
    const auto& prev_idx = _unlinked_index.get<by_previous>();
    return prev_idx.find(id) != prev_idx.end();
  });
}

item_ptr fork_database::fetch_block_unlocked(const block_id_type& id, bool search_linked_blocks_only)const
{
  auto& index = _index.get<block_id>();
  auto itr = index.find(id);
  if (itr != index.end())
    return *itr;
  if (!search_linked_blocks_only)
  {
    const auto& unlinked_index = _unlinked_index.get<block_id>();
    const auto unlinked_itr = unlinked_index.find(id);
    if (unlinked_itr != unlinked_index.end())
      return *unlinked_itr;
  }
  return item_ptr();
}

item_ptr fork_database::fetch_block(const block_id_type& id, bool search_linked_blocks_only)const
{
  return with_read_lock([&]() { return fetch_block_unlocked(id, search_linked_blocks_only); });
}

vector<item_ptr> fork_database::fetch_block_by_number_unlocked(uint32_t num)const
{
  try
  {
    vector<item_ptr> result;
    auto const& block_num_idx = _index.get<block_num>();
    auto itr = block_num_idx.lower_bound(num);
    while( itr != block_num_idx.end() && itr->get()->get_block_num() == num )
    {
      result.push_back( *itr );
      ++itr;
    }
    return result;
  }
  FC_LOG_AND_RETHROW()
}

vector<item_ptr> fork_database::fetch_block_by_number(uint32_t num)const
{
  try
  {
    return with_read_lock( [&]() {
      return fetch_block_by_number_unlocked(num);
    });
  }
  FC_LOG_AND_RETHROW()
}

vector<item_ptr> fork_database::fetch_heads() const
{
  return with_read_lock([&](){
    vector<item_ptr> result;
    const auto& prev_idx = _index.get<by_previous>();
    const auto& block_num_idx = _index.get<block_num>();
    std::copy_if(block_num_idx.begin(), block_num_idx.end(), std::back_inserter(result),
                 [&](const item_ptr& fork_item) {
      return prev_idx.find(fork_item->get_block_id()) == prev_idx.end();
    });
    // find_new_last_irreversible_block() depends on the order of heads, so it has to be the same on every node:
    // equal block numbers are ordered by block id (its bytes), not by arrival order or a node's hash seed
    std::sort(result.begin(), result.end(), [](const item_ptr& a, const item_ptr& b) {
      if (a->get_block_num() != b->get_block_num())
        return a->get_block_num() < b->get_block_num();
      return a->get_block_id() < b->get_block_id();
    });
    return result;
  });
}

std::map<account_name_type, block_id_type> fork_database::get_last_block_generated_by_each_witness() const
{
  return with_read_lock([&](){
    std::map<account_name_type, block_id_type> result;

    const auto& block_num_idx = _index.get<block_num>();
    for (const item_ptr& fork_item : block_num_idx)
    {
      // an unchecked block may name a witness that didn't produce it
      if (fork_item->unchecked)
        continue;
      // push_block() refuses longer names; skip one rather than throw on stored data, since this walk is part of
      // every irreversibility computation
      const std::string& witness = fork_item->get_block_header().witness;
      if (witness.size() <= HIVE_MAX_ACCOUNT_NAME_LENGTH)
        result[witness] = fork_item->get_block_id();
    }

    return result;
  });
}

time_point_sec fork_database::head_block_time(fc::microseconds wait_for_microseconds)const
{ try {
  return with_read_lock( [&]() {
    return _head ? _head->get_block_header().timestamp : time_point_sec();
  }, wait_for_microseconds);
} FC_RETHROW_EXCEPTIONS(warn, "") }

uint32_t fork_database::head_block_num(fc::microseconds wait_for_microseconds)const
{ try {
  return with_read_lock( [&]() {
    return _head ? _head->get_block_num() : 0;
  }, wait_for_microseconds);
} FC_RETHROW_EXCEPTIONS(warn, "") }

block_id_type fork_database::head_block_id(fc::microseconds wait_for_microseconds)const
{ try {
  return with_read_lock( [&]() {
    return _head ? _head->get_block_id() : block_id_type();
  }, wait_for_microseconds);
} FC_RETHROW_EXCEPTIONS(warn, "") }


std::optional<pair<fork_database::branch_type,fork_database::branch_type>> fork_database::fetch_branch_from(block_id_type first, block_id_type second)const
{ try {
  return with_read_lock( [&]() -> std::optional<pair<branch_type,branch_type>> {
    // This function gets a branch (i.e. vector<fork_item>) leading
    // back to the most recent common ancestor.
    pair<branch_type,branch_type> result;
    auto first_branch_itr = _index.get<block_id>().find(first);
    FC_ASSERT(first_branch_itr != _index.get<block_id>().end());
    auto first_branch = *first_branch_itr;
  
    auto second_branch_itr = _index.get<block_id>().find(second);
    FC_ASSERT(second_branch_itr != _index.get<block_id>().end());
    auto second_branch = *second_branch_itr;
  
    // a block whose parent set_max_size() already removed ends its branch
    while( first_branch->get_block_num() > second_branch->get_block_num() )
    {
      result.first.push_back(first_branch);
      first_branch = first_branch->prev.lock();
      if (!first_branch)
        return {};
    }
    while( second_branch->get_block_num() > first_branch->get_block_num() )
    {
      result.second.push_back( second_branch );
      second_branch = second_branch->prev.lock();
      if (!second_branch)
        return {};
    }
    while( first_branch->previous_id() != second_branch->previous_id() )
    {
      result.first.push_back(first_branch);
      result.second.push_back(second_branch);
      first_branch = first_branch->prev.lock();
      second_branch = second_branch->prev.lock();
      if (!first_branch || !second_branch)
        return {};
    }
    if (first_branch && second_branch &&
        first_branch->get_block_id() != second_branch->get_block_id())
    {
      result.first.push_back(first_branch);
      result.second.push_back(second_branch);
    }
    return result;
  });
} FC_CAPTURE_AND_RETHROW( (first)(second) ) }

shared_ptr<fork_item> fork_database::walk_main_branch_to_num_unlocked( uint32_t block_num )const
{
  shared_ptr<fork_item> next = _head; //don't call head(), we already have a read lock
  if( !next || block_num > next->get_block_num() )
    return shared_ptr<fork_item>();

  // a branch whose parent link expired below the head ends there: nothing is found
  while( next.get() != nullptr && next->get_block_num() > block_num )
    next = next->prev.lock();
  return next;
}

shared_ptr<fork_item> fork_database::walk_main_branch_to_num( uint32_t block_num )const
{
  return with_read_lock( [&]() {
    return walk_main_branch_to_num_unlocked( block_num );
  });
}

shared_ptr<fork_item> fork_database::fetch_block_on_main_branch_by_number( uint32_t block_num, fc::microseconds wait_for_microseconds )const
{
  return with_read_lock( [&]() {
    return fetch_block_on_main_branch_by_number_unlocked(block_num);
  }, wait_for_microseconds);
}

shared_ptr<fork_item> fork_database::fetch_block_on_main_branch_by_number_unlocked( uint32_t block_num )const
{
  if (!_head || block_num > _head->get_block_num())
    return shared_ptr<fork_item>();
  vector<item_ptr> blocks = fetch_block_by_number_unlocked(block_num);
  if( blocks.size() == 1 )
    return blocks[0];
  if( blocks.size() == 0 )
    return shared_ptr<fork_item>();
  return walk_main_branch_to_num_unlocked(block_num);
}

vector<fork_item> fork_database::fetch_block_range_on_main_branch_by_number( const uint32_t first_block_num, const uint32_t count, fc::microseconds wait_for_microseconds )const
{
  return with_read_lock( [&]() {
    vector<fork_item> results;

    if (!_head ||
        _head->get_block_num() < first_block_num)
      return results;
  
    // the caller is asking for blocks from first_block_num ... last_desired_block_num
    const uint32_t last_desired_block_num = first_block_num + count - 1;
  
    // but if the head block isn't to last_desired_block_num yet, the latest we can have is the head block
    const uint32_t last_block_num = std::min(last_desired_block_num, _head->get_block_num());
  
    // look up that last block and see if we have it
    const auto& block_num_idx = _index.get<block_num>();
    const auto fork_items_for_last_block_num = boost::make_iterator_range(block_num_idx.equal_range(last_block_num));
    // if we don't have it (it has already been moved to the block log), return an empty list
    if (fork_items_for_last_block_num.empty())
      return results;
    
    // otherwise, walk backwards from that block, collecting blocks along the way.  Stop when
    // we either reach the first block the caller asked for, or we run out of blocks in the fork database
    shared_ptr<fork_item> item;
    if (std::next(fork_items_for_last_block_num.begin()) == fork_items_for_last_block_num.end()) // if exactly one block numbered last_block_num
      item = fork_items_for_last_block_num.front();
    else
      item = walk_main_branch_to_num_unlocked(last_block_num);
  
    for (; item && item->get_block_num() >= first_block_num; item = item->prev.lock())
      results.push_back(*item);
    // the blocks below the lowest one returned are read from the block log, so the range has to reach down to the
    // first block asked for or to the oldest block kept; a branch whose parent link expired above both doesn't
    if (!item && !results.empty() && results.back().get_block_num() > first_block_num &&
        results.back().get_block_num() > (*block_num_idx.begin())->get_block_num())
      return vector<fork_item>();
  
    // we collected the blocks in descending order, reverse that order
    boost::reverse(results);
  
    return results;
  }, wait_for_microseconds);
}

void fork_database::set_head(shared_ptr<fork_item> h)
{
  with_write_lock( [&]() {
    _head = std::move( h );
  });
}

const item_ptr fork_database::get_head() const
{
  return with_read_lock( [&]() {
    return _head;
  });
}

void fork_database::remove(block_id_type id)
{
  with_write_lock( [&]() {
    if (_head && _head->get_block_id() == id)
      _head = _head->prev.lock();
    _index.get<block_id>().erase(id);
  });
}

void fork_database::discard_branch(const block_id_type& first_block_id, item_ptr new_head, bool lasting)
{
  with_write_lock( [&]() {
    _head = std::move( new_head );
    remove_branch(first_block_id, lasting);
  });
}

void fork_database::remove_branch(const block_id_type& first_block_id, bool lasting)
{
  std::vector<block_id_type> to_remove{ first_block_id };
  while( !to_remove.empty() )
  {
    const block_id_type id = to_remove.back();
    to_remove.pop_back();
    // a block that doesn't link yet may build on any of them as well
    for( fork_multi_index_type* index : { &_index, &_unlinked_index } )
    {
      const auto& prev_idx = index->get<by_previous>();
      for( auto [ itr, end ] = prev_idx.equal_range( id ); itr != end; ++itr )
        to_remove.push_back( (*itr)->get_block_id() );
      index->get<block_id>().erase( id );
    }
    if( lasting )
      remember_discarded_block( id );
  }
}

uint32_t fork_database::get_last_irreversible_block_num() const
{
  return with_read_lock([&]() {
    const auto& block_num_idx = _index.get<block_num>();
    // The oldest block in the fork database is always the last irreversible block
    return (*block_num_idx.begin())->get_block_num();
  });
}

std::vector<block_id_type> fork_database::get_blockchain_synopsis(block_id_type reference_point, uint32_t number_of_blocks_after_reference_point, 
                                                                  /* out */ fc::optional<uint32_t>& block_number_needed_from_block_log)const
{ try {
  return with_read_lock([&]() {
    std::vector<block_id_type> synopsis;

    if (!_head)
      return synopsis; // we have no blocks
    
    // if we have blocks, we expect the index to be useful
    assert(!_index.empty());

    synopsis.reserve(30);

    const auto& block_num_idx = _index.get<block_num>();
    // The oldest block in the fork database is always the last irreversible block
    uint32_t last_irreversible_block_num = (*block_num_idx.begin())->get_block_num();


    // there are several cases: 
    // - no reference point given: 
    //     we return a summary of last_irreversible up through the current head block
    // - reference point is at or before the last_irreversible_block
    //     !!! problem: we don't know if the reference point is on the main
    //         chain because we don't have access to the block log !!!
    //     if the reference point is on the main chain:
    //       our summary would just be the reference point
    //     if not
    //       ??? we can't actually construct a synopsis that would be useful ???
    // - reference point is after last_irreversible_block
    //     return a summary of the chain from last_irreversible through reference_point


    // if no reference point specified, summarize the main chain from the last_irreversible_block up to the head_block
    // (same behavior as if the reference point was our head block)
    if (reference_point == block_id_type())
      reference_point = _head->get_block_id();

    uint32_t reference_point_block_num = protocol::block_header::num_from_id(reference_point);
    //edump((last_irreversible_block_num)(reference_point_block_num)(_head->num));
    //edump((reference_point_block_num)(last_irreversible_block_num));
    if (reference_point_block_num < last_irreversible_block_num)
    {
      // this is a weird case, the reference point is before anything in the
      // fork database, so we can't put anything in the synopsis.  The caller
      // will need to supply the reference point if it's in the main chain, 
      // or throw if not
      block_number_needed_from_block_log = reference_point_block_num;
      //edump((block_number_needed_from_block_log)(synopsis));
      return synopsis;
    }

    // set low_block_num to the number of the first block in the final synopsis
    // usually it will be last_irreversible, unless there is none
    uint32_t low_block_num = last_irreversible_block_num ? last_irreversible_block_num : 1;


    // the node is asking for a summary of the block chain up to the reference
    // block, and the reference block should be in the fork database
    const auto& block_id_index = _index.get<block_id>();
    auto reference_point_iter = block_id_index.find(reference_point);
    if (reference_point_iter == block_id_index.end())
    {
      // we've got a problem: the block number indicates the block should 
      // be in the fork database, but it's not.  A well-behaved peer
      // shouldn't cause this situation
      // maybe throw here???
      //edump((last_irreversible_block_num)(reference_point_block_num)(_head->get_block_id())(reference_point));
      FC_THROW("Unable to construct a useful synopsis because we can't find the reference block in the fork database");
    }

    std::vector<block_id_type> block_ids_on_this_fork;

    item_ptr next = *reference_point_iter;
    while (next.get())
    {
      block_ids_on_this_fork.push_back(next->get_block_id());
      next = next->prev.lock();
    }
    // the synopsis is counted from the last irreversible block, which a branch whose parent link expired above it
    // doesn't reach
    if (protocol::block_header::num_from_id(block_ids_on_this_fork.back()) != last_irreversible_block_num)
      FC_THROW("Unable to construct a useful synopsis because the branch of the reference block doesn't reach the last irreversible block");

    // block_ids_on_this_fork now contains
    // [reference_point, ..., first_reversible_block, last_irreversible_block]

    // at this point:
    // low_block_num is the block before the first block we can undo,
    // high_block_num is the block number of the reference block, or the end of the chain if no reference provided

    // true_high_block_num is the ending block number after the network code appends any item ids it
    // knows about that we don't
    uint32_t true_high_block_num = reference_point_block_num + number_of_blocks_after_reference_point;
    //idump((low_block_num)(reference_point_block_num)(true_high_block_num));
    do
    {
      synopsis.push_back(block_ids_on_this_fork[block_ids_on_this_fork.size() - (low_block_num - last_irreversible_block_num) - 1]);
      low_block_num += (true_high_block_num - low_block_num + 2) / 2;
    }
    while (low_block_num <= reference_point_block_num);
    return synopsis;
  });    
} FC_LOG_AND_RETHROW() }

} } // hive::chain
