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
    _sync_block_bytes = 0;
    _sync_block_bytes_by_peer.clear();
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
                                                uint64_t sync_peer)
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
  item->sync_peer = unchecked ? sync_peer : 0;
  push_outcome outcome = push_outcome::stored;
  uint64_t sync_block_bytes = 0;
  uint64_t sync_block_bytes_of_peer = 0;
  uint64_t sync_block_budget = 0;
  const item_ptr new_head = with_write_lock([&]() {
    item->stored_order = _next_stored_order++;
    try 
    {
      outcome = _push_block(item);
      sync_block_bytes = _sync_block_bytes;
      sync_block_bytes_of_peer = get_sync_block_bytes_of_unlocked(item->sync_peer);
      sync_block_budget = _sync_block_budget;
      if (outcome != push_outcome::stored)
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
  // the p2p layer pauses the sync with the connection, as what it delivers next builds on this block
  HIVE_ASSERT(outcome != push_outcome::sync_block_without_parent, sync_block_refused_exception,
              "Unchecked sync block ${block_id} (#${block_num}) not stored: its parent is not stored",
              ("block_id", item->get_block_id())("block_num", item->get_block_num()));
  HIVE_ASSERT(outcome != push_outcome::sync_block_height_full, sync_block_refused_exception,
              "Unchecked sync block ${block_id} (#${block_num}) not stored: the connection that delivered it holds ${count} "
              "unchecked sync blocks at its height", ("block_id", item->get_block_id())("block_num", item->get_block_num())
              ("count", MAX_UNCHECKED_BLOCKS_PER_HEIGHT));
  HIVE_ASSERT(outcome != push_outcome::over_sync_block_share, sync_block_refused_exception,
              "Unchecked sync block ${block_id} (#${block_num}) not stored: the connection that delivered it holds ${bytes} "
              "bytes of unchecked sync blocks, its share of their ${budget} bytes", ("block_id", item->get_block_id())
              ("block_num", item->get_block_num())("bytes", sync_block_bytes_of_peer)("budget", sync_block_budget));
  HIVE_ASSERT(outcome != push_outcome::over_sync_block_budget, sync_block_refused_exception,
              "Unchecked sync block ${block_id} (#${block_num}) not stored: the unchecked sync blocks stored take ${bytes} of "
              "their ${budget} bytes", ("block_id", item->get_block_id())("block_num", item->get_block_num())
              ("bytes", sync_block_bytes)("budget", sync_block_budget));
  return new_head;
}

template< typename Iterator >
bool fork_database::remove_unchecked_block(fork_multi_index_type& index, Iterator begin, Iterator end, const item_ptr& item)
{
  // The block removed is the one stored first among the unchecked blocks no stored block builds on, linked or not.
  // A block something builds on is never removed: what builds on it would lose its parent. Neither is the head nor
  // the parent of @p item, which is about to be built on.
  const auto& linked_children = _index.get<by_previous>();
  const auto& unlinked_children = _unlinked_index.get<by_previous>();
  auto oldest = end;
  for (auto itr = begin; itr != end; ++itr)
  {
    const item_ptr& candidate = *itr;
    const block_id_type& id = candidate->get_block_id();
    if (candidate == _head || id == item->previous_id() ||
        linked_children.find(id) != linked_children.end() || unlinked_children.find(id) != unlinked_children.end())
      continue;
    if (oldest == end || candidate->stored_order < (*oldest)->stored_order)
      oldest = itr;
  }
  if (oldest == end)
    return false;
  dlog("Removing unchecked block ${id} (#${num}) to make room for unchecked block ${new_id} (#${new_num})",
       ("id", (*oldest)->get_block_id())("num", (*oldest)->get_block_num())
       ("new_id", item->get_block_id())("new_num", item->get_block_num()));
  index.get<by_unchecked_block_num>().erase(oldest);
  return true;
}

uint32_t fork_database::highest_sync_block_num_of(uint64_t sync_peer) const
{
  const auto [ begin, end ] = _index.get<by_sync_owner>().equal_range(boost::make_tuple(sync_peer));
  return begin == end ? 0 : (*std::prev(end))->get_block_num();
}

uint64_t fork_database::sync_block_share(uint64_t sync_peer) const
{
  const uint64_t holders = _sync_block_bytes_by_peer.size() + (_sync_block_bytes_by_peer.count(sync_peer) ? 0 : 1);
  return std::max(_sync_block_budget / holders, MIN_SYNC_BLOCK_SHARE);
}

uint64_t fork_database::sync_peer_to_make_room_for(const item_ptr& item, const std::set<uint64_t>& passed_over) const
{
  const uint64_t share = sync_block_share(item->sync_peer);
  const uint32_t height = std::max(highest_sync_block_num_of(item->sync_peer), item->get_block_num());
  uint64_t over_share = 0;
  uint32_t over_share_height = 0;
  uint64_t lowest = 0;
  uint32_t lowest_height = height;
  for (const auto& [ sync_peer, bytes ] : _sync_block_bytes_by_peer)
  {
    if (sync_peer == item->sync_peer || passed_over.count(sync_peer))
      continue;
    const uint32_t peer_height = highest_sync_block_num_of(sync_peer);
    // a connection that came first could take the whole budget, and nothing it holds may be lower than what comes next
    if (bytes > share && (!over_share || peer_height < over_share_height))
    {
      over_share = sync_peer;
      over_share_height = peer_height;
    }
    if (peer_height < lowest_height)
    {
      lowest = sync_peer;
      lowest_height = peer_height;
    }
  }
  return over_share ? over_share : lowest;
}

fork_database::push_outcome fork_database::make_room_for_sync_block(const item_ptr& item)
{
  const auto& owner_idx = _index.get<by_sync_owner>();
  if (owner_idx.count(boost::make_tuple(item->sync_peer, item->get_block_num())) >= MAX_UNCHECKED_BLOCKS_PER_HEIGHT)
    return push_outcome::sync_block_height_full;
  const uint64_t bytes = item->get_sync_block_bytes();
  const uint64_t share = sync_block_share(item->sync_peer);
  const uint64_t bytes_of_peer = get_sync_block_bytes_of_unlocked(item->sync_peer);
  push_outcome outcome = push_outcome::stored;
  if (bytes_of_peer + bytes > share)
    outcome = push_outcome::over_sync_block_share;
  // a connection keeps what the head's branch has of its blocks, so each one is asked once
  std::set<uint64_t> discarded;
  while (outcome == push_outcome::stored && _sync_block_bytes + bytes > _sync_block_budget)
  {
    const uint64_t sync_peer = sync_peer_to_make_room_for(item, discarded);
    if (!sync_peer)
    {
      outcome = push_outcome::over_sync_block_budget;
      break;
    }
    dlog("Removing the unchecked sync blocks of connection ${sync_peer}, up to #${num}, to make room for unchecked sync "
         "block ${new_id} (#${new_num})", (sync_peer)("num", highest_sync_block_num_of(sync_peer))
         ("new_id", item->get_block_id())("new_num", item->get_block_num()));
    discard_sync_blocks_unlocked(sync_peer, item);
    discarded.insert(sync_peer);
  }
  if (outcome == push_outcome::stored)
    return outcome;
  const fc::time_point now = fc::time_point::now();
  if (now - _last_sync_block_budget_log_time >= fc::seconds(SYNC_BLOCK_BUDGET_LOG_INTERVAL_SECONDS))
  {
    _last_sync_block_budget_log_time = now;
    wlog("Not storing unchecked sync block ${id} (#${num}): the unchecked blocks stored by sync take ${bytes} of their "
         "${budget} bytes (sync-unchecked-blocks-budget), the connection that delivered it ${bytes_of_peer} of its share of "
         "${share}. A split whose blocks from the fork point to one above our head take more than one connection's share "
         "can't be switched to until sync-unchecked-blocks-budget is raised or fewer connections sync",
         ("id", item->get_block_id())("num", item->get_block_num())("bytes", _sync_block_bytes)("budget", _sync_block_budget)
         (bytes_of_peer)(share));
  }
  return outcome;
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

fork_database::push_outcome fork_database::_push_block(const item_ptr& item)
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
  item->by_sync = item->unchecked && item->sync_peer != 0;
  //if we can't link the new item all the way back to genesis block,
  // throw an unlinkable block exception
  if (_head && item->previous_id() != block_id_type())
  {
    auto& index = _index.get<block_id>();
    auto itr = index.find(item->previous_id());
    // a sync brings a branch's blocks in order, so this one builds on a block that wasn't stored; it is asked for again
    if (itr == index.end() && item->by_sync)
      return push_outcome::sync_block_without_parent;
    if (itr == index.end() && item->unchecked && !make_room_for_unchecked_block(_unlinked_index, item))
      return push_outcome::dropped;
    HIVE_ASSERT(itr != index.end(), unlinkable_block_exception, "block does not link to known chain");
    FC_ASSERT(!(*itr)->invalid);
    item->prev = *itr;
  }
  if (item->by_sync)
  {
    const push_outcome room = make_room_for_sync_block(item);
    if (room != push_outcome::stored)
      return room;
  }
  else if (item->unchecked && !make_room_for_unchecked_block(_index, item))
    return push_outcome::dropped;
  
  if (_index.insert(item).second)
    count_sync_block(item);
  // stored again, so what builds on it may be stored too
  if (_discarded_block_id_set.erase(item->get_block_id()))
    _discarded_block_ids.erase(std::find(_discarded_block_ids.begin(), _discarded_block_ids.end(), item->get_block_id()));
  // if we don't have a head block or this is the next block or on a longer fork than our head block
  //   make this the new head block
  if (!_head || item->get_block_num() > _head->get_block_num())
    _head = item;

  _push_next(item); // check for any unlinked blocks that can now be linked to our fork
  return push_outcome::stored;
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
void fork_database::_push_next( const item_ptr& new_item )
{
    auto& prev_idx = _unlinked_index.get<by_previous>();

    auto itr = prev_idx.find( new_item->get_block_id() );
    while( itr != prev_idx.end() )
    {
      auto tmp = *itr;
      prev_idx.erase( itr );
      try
      {
        _push_block( tmp );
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
        {
          uncount_sync_block(*itr);
          by_num_idx.erase(itr);
        }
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

bool fork_database::mark_checked(const block_id_type& id)
{
  return with_write_lock( [&]() {
    auto& index = _index.get<block_id>();
    auto itr = index.find(id);
    if (itr == index.end() || !(*itr)->unchecked)
      return false;
    uncount_sync_block(*itr);
    index.modify(itr, [](item_ptr& item) { item->unchecked = false; });
    return true;
  });
}

bool fork_database::mark_released(const block_id_type& id)
{
  return with_write_lock( [&]() {
    const item_ptr item = fetch_block_unlocked(id, true);
    if (!item || !item->release_pending)
      return false;
    // not a key of any index
    item->release_pending = false;
    return true;
  });
}

void fork_database::set_sync_block_budget(uint64_t bytes)
{
  with_write_lock( [&]() {
    _sync_block_budget = bytes;
  });
}

uint64_t fork_database::get_sync_block_bytes() const
{
  return with_read_lock( [&]() {
    return _sync_block_bytes;
  });
}

uint64_t fork_database::get_sync_block_bytes_of(uint64_t sync_peer) const
{
  return with_read_lock( [&]() {
    return get_sync_block_bytes_of_unlocked(sync_peer);
  });
}

uint64_t fork_database::get_sync_block_bytes_of_unlocked(uint64_t sync_peer) const
{
  const auto itr = _sync_block_bytes_by_peer.find(sync_peer);
  return itr == _sync_block_bytes_by_peer.end() ? 0 : itr->second;
}

void fork_database::count_sync_block(const item_ptr& item)
{
  const uint64_t bytes = item->get_sync_block_bytes();
  if (!bytes)
    return;
  _sync_block_bytes += bytes;
  _sync_block_bytes_by_peer[item->sync_peer] += bytes;
}

void fork_database::uncount_sync_block(const item_ptr& item)
{
  const uint64_t bytes = item->get_sync_block_bytes();
  if (!bytes)
    return;
  _sync_block_bytes -= bytes;
  const auto itr = _sync_block_bytes_by_peer.find(item->sync_peer);
  itr->second -= bytes;
  if (!itr->second)
    _sync_block_bytes_by_peer.erase(itr);
}

void fork_database::discard_sync_blocks(uint64_t sync_peer)
{
  with_write_lock( [&]() {
    discard_sync_blocks_unlocked(sync_peer);
  });
}

void fork_database::discard_sync_blocks_unlocked(uint64_t sync_peer, const item_ptr& child)
{
  if (!sync_peer)
    return;
  const auto [ begin, end ] = _index.get<by_sync_owner>().equal_range(boost::make_tuple(sync_peer));
  const std::vector<item_ptr> held(begin, end);
  if (held.empty())
    return;
  std::unordered_set<const fork_item*> main_branch;
  for (item_ptr block = _head; block && block->get_block_num() >= held.front()->get_block_num(); block = block->prev.lock())
    main_branch.insert(block.get());
  const auto& children = _index.get<by_previous>();
  auto& id_idx = _index.get<block_id>();
  uint32_t passed = 0;
  uint32_t removed = 0;
  // the highest first, so that a block another connection builds on is known before the blocks below it
  for (auto block_itr = held.rbegin(); block_itr != held.rend(); ++block_itr)
  {
    const item_ptr& block = *block_itr;
    const block_id_type& id = block->get_block_id();
    const auto itr = id_idx.find(id);
    if (itr == id_idx.end() || main_branch.count(block.get()))
      continue;
    uint64_t heir = child && child->previous_id() == id ? child->sync_peer : 0;
    for (auto [ child_itr, children_end ] = children.equal_range(id); !heir && child_itr != children_end; ++child_itr)
    {
      const uint64_t owner = (*child_itr)->get_sync_owner();
      if (owner && owner != sync_peer)
        heir = owner;
    }
    if (heir)
    {
      uncount_sync_block(block);
      id_idx.modify(itr, [heir](item_ptr& item) { item->sync_peer = heir; });
      count_sync_block(block);
      ++passed;
    }
    else
    {
      discard_branch_unlocked(id, false);
      ++removed;
    }
  }
  dlog("Removed ${removed} unchecked sync blocks of connection ${sync_peer}, with the blocks built on them; ${passed} "
       "others, which blocks of other connections build on, are held by those", (removed)(sync_peer)(passed));
}

void fork_database::erase_linked_block(const block_id_type& id)
{
  auto& index = _index.get<block_id>();
  const auto itr = index.find(id);
  if (itr == index.end())
    return;
  uncount_sync_block(*itr);
  index.erase(itr);
}

bool fork_database::is_discarded_block(const block_id_type& id)const
{
  return with_read_lock( [&]() {
    return _discarded_block_id_set.find(id) != _discarded_block_id_set.end();
  });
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
    erase_linked_block(id);
  });
}

void fork_database::discard_branch(const block_id_type& first_block_id, item_ptr new_head, bool lasting)
{
  with_write_lock( [&]() {
    _head = std::move( new_head );
    discard_branch_unlocked( first_block_id, lasting );
  });
}

void fork_database::discard_branch_unlocked(const block_id_type& first_block_id, bool lasting)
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
    }
    erase_linked_block( id );
    _unlinked_index.get<block_id>().erase( id );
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
