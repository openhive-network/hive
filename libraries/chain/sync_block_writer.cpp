#include <hive/chain/sync_block_writer.hpp>

#include <hive/chain/block_flow_control.hpp>
#include <hive/chain/block_storage_interface.hpp>
#include <hive/chain/database_exceptions.hpp>
#include <hive/chain/fork_block_check.hpp>
#include <hive/chain/fork_database.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/shared_db_merkle.hpp>
#include <hive/chain/detail/state/witness_objects.hpp>

#include <boost/scope_exit.hpp>

namespace hive { namespace chain {

namespace {

/// whether a block that failed with @p e to be applied can never be applied: a failed check of the block itself.  A
/// failure of a plugin, of the node's storage, of a hardfork the node doesn't know, or of a copy of the body that
/// doesn't match the header may not happen to the same block again
bool is_lasting_failure( const fc::exception& e )
{
  if( dynamic_cast< const plugin_exception* >( &e ) != nullptr )
    return dynamic_cast< const not_enough_rc_exception* >( &e ) != nullptr;
  if( dynamic_cast< const unknown_hardfork_exception* >( &e ) != nullptr ||
      dynamic_cast< const undo_database_exception* >( &e ) != nullptr ||
      dynamic_cast< const block_log_exception* >( &e ) != nullptr ||
      dynamic_cast< const block_body_mismatch_exception* >( &e ) != nullptr )
    return false;
  return dynamic_cast< const fc::assert_exception* >( &e ) != nullptr;
}

} // namespace

sync_block_writer::sync_block_writer( block_storage_i& bs,
                                      database& db, application& app )
  : _block_storage( bs ), _reader( _fork_db, _block_storage ),
    _db( db ), _app( app )
{}

const block_read_i& sync_block_writer::get_block_reader()
{
  return _reader;
}

void sync_block_writer::store_block( uint32_t current_irreversible_block_num,
  uint32_t state_head_block_number )
{
  const auto fork_head = _fork_db.head();
  if (fork_head)
    FC_ASSERT(fork_head->get_block_num() == state_head_block_number,
              "Fork Head Block Number: ${fork_head}, Chain Head Block Number: ${chain_head}",
              ("fork_head", fork_head->get_block_num())("chain_head", state_head_block_number));

  // output to block log based on new last irreverisible block num
  std::shared_ptr<full_block_type> tmp_head = _block_storage.head_block();
  uint32_t blocklog_head_num = tmp_head ? tmp_head->get_block_num() : 0;
  vector<item_ptr> blocks_to_write;
  if( blocklog_head_num < current_irreversible_block_num )
  {
    // Check for all blocks that we want to write out to the block log but don't write any
    // unless we are certain they all exist in the fork db
    while( blocklog_head_num < current_irreversible_block_num )
    {
      item_ptr block_ptr = _fork_db.fetch_block_on_main_branch_by_number( blocklog_head_num + 1 );
      FC_ASSERT( block_ptr, "Current fork in the fork database does not contain the last_irreversible_block" );
      blocks_to_write.push_back( block_ptr );
      blocklog_head_num++;
    }

    for( auto block_itr = blocks_to_write.begin(); block_itr != blocks_to_write.end(); ++block_itr )
      _block_storage.append( block_itr->get()->full_block, _is_at_live_sync );

    if( not blocks_to_write.empty() )
      _db.set_last_irreversible_block_data( blocks_to_write.rbegin()->get()->full_block );

    _block_storage.flush_head_storage();
  }

  // This deletes blocks from the fork db
  _fork_db.set_max_size( state_head_block_number - current_irreversible_block_num + 1 );
}

void sync_block_writer::pop_block()
{
  _fork_db.pop_block();
}

void sync_block_writer::set_block_release_callback( block_release_t release )
{
  std::lock_guard<std::mutex> guard( _block_release_mutex );
  _block_release = std::move( release );
}

void sync_block_writer::release_blocks( const std::vector< item_ptr >& items )
{
  std::vector< std::shared_ptr< full_block_type > > full_blocks;
  for( const item_ptr& item : items )
    if( _fork_db.mark_released( item->get_block_id() ) )
      full_blocks.push_back( item->full_block );
  if( full_blocks.empty() )
    return;
  std::lock_guard<std::mutex> guard( _block_release_mutex );
  if( _block_release )
    for( const auto& full_block : full_blocks )
      _block_release( full_block );
}

void sync_block_writer::check_merkle_root( const full_block_type& full_block, uint32_t skip ) const
{
  // The block id covers only the header, so a copy with a genuine id can still carry a wrong body.  Reject it
  // before it enters fork_db: once stored, the id counts as known and the genuine copy would never be fetched.
  // For blocks from p2p the root was already computed by the worker thread pool, so this only reads it.
  if( !( skip & database::skip_merkle_check ) )
  {
    const checksum_type& header_merkle_root = full_block.get_block_header().transaction_merkle_root;
    const checksum_type& merkle_root = full_block.get_merkle_root();
    HIVE_ASSERT( is_acceptable_merkle_root( full_block.get_block_num(), header_merkle_root, merkle_root ),
      block_body_mismatch_exception, "Block body does not match the transaction_merkle_root of its header",
      ( "block_num", full_block.get_block_num() )( "id", full_block.get_block_id() )( header_merkle_root )( merkle_root ) );
  }
}

bool sync_block_writer::is_signed_by_named_witness( const full_block_type& full_block ) const
{
  const std::string& witness_name = full_block.get_block_header().witness;
  // no account has a longer name (and the conversion would throw)
  if( witness_name.size() > HIVE_MAX_ACCOUNT_NAME_LENGTH )
    return false;
  const witness_object* witness = _db.find_witness( witness_name );
  if( witness == nullptr )
    return false;
  try
  {
    return witness->signing_key == full_block.get_signing_key();
  }
  catch( const fc::exception& )
  {
    return false; // no key can be recovered from the signature
  }
}

fork_block_check_result sync_block_writer::check_fork_block( const full_block_type& full_block, const item_ptr& parent,
  const block_id_type& state_head_block_id )
{
  // push_block_without_state_change() checked a block it left to push_block() on the same head
  if( _last_fork_block_check && _last_fork_block_check->block_id == full_block.get_block_id() &&
      _last_fork_block_check->state_head_block_id == state_head_block_id )
  {
    fork_block_check_result check = std::move( _last_fork_block_check->result );
    _last_fork_block_check.reset();
    return check;
  }
  _last_fork_block_check.reset();
  fork_block_check_result check;
  try
  {
    check = _fork_block_checker.check( _db, full_block, parent, _fork_db.fetch_block( state_head_block_id, true ),
                                       [&]( uint32_t height ) { return _fork_db.fetch_block_by_number( height ); } );
  }
  catch( const fc::exception& e )
  {
    check.result = fork_block_check_result::verdict::unswitchable;
    check.reason = "it can't be checked: " + e.to_string();
  }
  return check;
}

void sync_block_writer::log_refused_fork_block( const full_block_type& full_block, const fork_block_check_result& check )
{
  const uint32_t block_num = full_block.get_block_num();
  if( block_num != _last_refused_fork_block_num )
  {
    _last_refused_fork_block_num = block_num;
    if( check.result == fork_block_check_result::verdict::unchecked )
      ilog( "Keeping block ${block_id} (#${block_num}) of another branch unchecked: ${reason}",
            ( "block_id", full_block.get_block_id() )( block_num )( "reason", check.reason ) );
    else
      ilog( "Not storing block ${block_id} (#${block_num}) of another branch: ${reason}",
            ( "block_id", full_block.get_block_id() )( block_num )( "reason", check.reason ) );
  }
}

void sync_block_writer::refuse_fork_block( const full_block_type& full_block, const fork_block_check_result& check,
  const block_flow_control& block_ctrl )
{
  log_refused_fork_block( full_block, check );
  _fork_db.refuse_branch( full_block.get_block_id() );
  if( check.result == fork_block_check_result::verdict::violates )
  {
    block_ctrl.on_fork_producer_refuse();
    return;
  }
  // as a refused switch to it would
  if( check.lowest_branch_block != block_id_type() )
    _fork_db.discard_branch( check.lowest_branch_block, _fork_db.head(), true );
  block_ctrl.on_fork_refuse();
}

void sync_block_writer::log_refused_block( const full_block_type& full_block )
{
  const uint32_t block_num = full_block.get_block_num();
  if( block_num != _last_refused_block_num )
  {
    _last_refused_block_num = block_num;
    ilog( "Not applying block ${block_id} (#${block_num}): its producer signature does not match the signing key of "
          "the witness it names", ( "block_id", full_block.get_block_id() )( block_num ) );
  }
}

item_ptr sync_block_writer::store_in_fork_db( const std::shared_ptr<full_block_type>& full_block,
  const block_flow_control& block_ctrl, bool unchecked, bool of_other_witness, bool held, const block_id_type& state_head_block_id,
  std::vector< item_ptr >* linked_blocks )
{
  // blocks stored before it that don't link yet were not checked; those that link to it now are, as they link
  fork_database::link_check_type link_check;
  item_ptr state_head;
  // what the linked blocks that passed carry to be marked checked, once the fork database is no longer locked
  std::vector< fork_block_check_result::promoted_block > promoted;
  if( linked_blocks != nullptr )
  {
    using link_check_result = fork_database::link_check_result;
    state_head = _fork_db.fetch_block( state_head_block_id, true );
    link_check = [&]( const item_ptr& item )
    {
      // the pushed block, stored unchecked as it links, was checked before
      if( item->get_block_id() == full_block->get_block_id() )
        return link_check_result::unchecked;
      fork_block_check_result check;
      try
      {
        // under the fork database's write lock
        check = _fork_block_checker.check( _db, *item->full_block, item->prev.lock(), state_head,
          [&]( uint32_t height ) { return _fork_db.fetch_block_by_number_unlocked( height ); } );
      }
      catch( const fc::exception& e )
      {
        check.result = fork_block_check_result::verdict::unswitchable;
        check.reason = "it can't be checked: " + e.to_string();
      }
      switch( check.result )
      {
        case fork_block_check_result::verdict::passed:
          // not indexed yet
          item->of_other_witness = check.of_other_witness;
          linked_blocks->push_back( item );
          promoted.insert( promoted.end(), check.promoted_blocks.begin(), check.promoted_blocks.end() );
          return link_check_result::checked;
        case fork_block_check_result::verdict::unchecked:
          log_refused_fork_block( *item->full_block, check );
          // not indexed yet
          item->held = check.held_at_height;
          return link_check_result::unchecked;
        default:
          log_refused_fork_block( *item->full_block, check );
          return link_check_result::refused;
      }
    };
  }
  const item_ptr new_head = _fork_db.push_block( full_block, unchecked, link_check, of_other_witness, held );
  if( linked_blocks != nullptr )
    promote_blocks( promoted, *linked_blocks );
  if( !new_head )
    return new_head;
  block_ctrl.on_fork_db_insert();
  // Inlined here former _maybe_warn_multiple_production( new_head->get_block_num() );
  {
    // logged once per height, with a bounded list: any number of blocks may share a height
    const uint32_t height = new_head->get_block_num();
    if( height != _last_collision_block_num )
    {
      const auto blocks = _fork_db.fetch_block_by_number( height );
      if( blocks.size() > 1 )
      {
        _last_collision_block_num = height;
        const size_t max_logged = 8;
        // the names are logged as stored, without a conversion that could throw here
        vector<std::pair<std::string, fc::time_point_sec>> witness_time_pairs;
        witness_time_pairs.reserve( std::min( blocks.size(), max_logged ) );
        for( const auto& b : blocks )
        {
          if( witness_time_pairs.size() == max_logged )
            break;
          witness_time_pairs.push_back( std::make_pair( b->get_block_header().witness, b->get_block_header().timestamp ) );
        }

        ilog( "Encountered block num collision at block ${height} due to a fork, ${count} blocks, witnesses are: ${witness_time_pairs}",
              (height)("count", blocks.size())(witness_time_pairs) );
      }
    }
  }
  return new_head;
}

void sync_block_writer::promote_blocks( const std::vector< fork_block_check_result::promoted_block >& blocks,
                                        std::vector< item_ptr >& released )
{
  for( const fork_block_check_result::promoted_block& block : blocks )
  {
    // under the fork database's write lock: the blocks at its height as they are now, with those marked before it
    const auto place = [&]( const item_ptr& item )
    {
      try
      {
        return place_promoted_fork_block( _db, item, block.of_other_witness,
          _fork_db.fetch_block_by_number_unlocked( item->get_block_num() ),
          [&]( const item_ptr& stored ) { return _fork_db.backing_unlocked( stored->get_block_id() ); } );
      }
      catch( const fc::exception& e )
      {
        wlog( "Keeping block ${block_id} unchecked: its place at its height can't be checked: ${e}",
              ( "block_id", item->get_block_id() )( "e", e.to_string() ) );
        return fork_database::promotion();
      }
    };
    if( _fork_db.promote( block.id, block.of_other_witness, place ) )
      if( item_ptr item = _fork_db.fetch_block( block.id, true ) )
        released.push_back( std::move( item ) );
  }
}

void sync_block_writer::refresh_fork_block_kinds( uint32_t common_block_num )
{
  try
  {
    _fork_block_checker.refresh_kinds( _db, common_block_num,
      [&]( uint32_t height ) { return _fork_db.fetch_block_by_number( height ); },
      [&]( const item_ptr& item, bool of_other_witness ) { _fork_db.set_of_other_witness( item->get_block_id(), of_other_witness ); },
      [&]( const item_ptr& item ) { return _fork_db.with_read_lock( [&]() { return _fork_db.backing_unlocked( item->get_block_id() ); } ); },
      [&]( const item_ptr& item ) { _fork_db.hold( item->get_block_id() ); } );
  }
  catch( const fc::exception& e )
  {
    elog( "Failed to refresh the kinds of the blocks of other branches: ${e}", ( "e", e.to_detail_string() ) );
  }
}

bool sync_block_writer::mark_checked( const item_ptr& item, uint32_t skip )
{
  if( skip & database::skip_witness_signature )
    return false;
  _fork_db.mark_checked( item->get_block_id() );
  return true;
}

bool sync_block_writer::refuse_block_on_discarded_block( const full_block_type& full_block,
  const block_flow_control& block_ctrl )
{
  const block_id_type& previous = full_block.get_block_header().previous;
  if( !_fork_db.is_discarded_block( previous ) )
    return false;
  // as many as any peer sends may come, so not logged at a level shown by default
  dlog( "Not storing block ${block_id} (#${block_num}): it builds on block ${previous}, which was removed as one that "
        "can't be applied", ( "block_id", full_block.get_block_id() )( "block_num", full_block.get_block_num() )( previous ) );
  // it can't be applied either, so neither can a block built on it
  _fork_db.refuse_branch( full_block.get_block_id() );
  block_ctrl.on_fork_refuse();
  return true;
}

bool sync_block_writer::push_block_without_state_change( const std::shared_ptr<full_block_type>& full_block,
  const block_flow_control& block_ctrl, uint32_t state_head_block_num, const block_id_type& state_head_block_id,
  uint32_t skip )
{
  if( refuse_block_on_discarded_block( *full_block, block_ctrl ) )
    return true;
  const block_id_type& previous = full_block->get_block_header().previous;
  if( previous == state_head_block_id )
  {
    if( ( skip & database::skip_witness_signature ) || !block_ctrl.refuses_mismatched_signature_quietly() ||
        is_signed_by_named_witness( *full_block ) )
      return false;
    // which the pending transactions may have changed in the state; push_block() decides then
    const std::string& witness_name = full_block->get_block_header().witness;
    if( witness_name.size() <= HIVE_MAX_ACCOUNT_NAME_LENGTH && _db.is_witness_updated_by_pending_transactions( witness_name ) )
      return false;
    check_merkle_root( *full_block, skip );
    log_refused_block( *full_block );
    block_ctrl.on_fork_refuse();
    return true;
  }

  const item_ptr parent = _fork_db.fetch_block( previous, true );
  if( !parent && !_fork_db.is_known_block( full_block->get_block_id() ) )
  {
    // kept unchecked until it links
    check_merkle_root( *full_block, skip );
    store_in_fork_db( full_block, block_ctrl, true, false, false, state_head_block_id, nullptr );
    block_ctrl.on_fork_unchecked();
    return true;
  }
  // a copy of a block stored already is left to push_block(), which neither checks nor refuses it
  if( _fork_db.is_known_block( full_block->get_block_id() ) )
    return false;
  // the state at the fork point is kept by the undo states, which the pending transactions only add to
  const fork_block_check_result check = check_fork_block( *full_block, parent, state_head_block_id );
  // stored, a block may change the state when it is above the head, or links blocks stored before it: push_block()
  // stores it then, taking this result for the same block on the same head
  const bool may_change_state = full_block->get_block_num() > state_head_block_num ||
                                _fork_db.has_unlinked_child( full_block->get_block_id() );
  if( check.result == fork_block_check_result::verdict::passed ||
      ( check.result == fork_block_check_result::verdict::unchecked && may_change_state ) )
  {
    _last_fork_block_check = last_fork_block_check{ full_block->get_block_id(), state_head_block_id, check };
    return false;
  }
  check_merkle_root( *full_block, skip );
  if( check.result == fork_block_check_result::verdict::unchecked )
  {
    log_refused_fork_block( *full_block, check );
    store_in_fork_db( full_block, block_ctrl, true, false, check.held_at_height, state_head_block_id, nullptr );
    block_ctrl.on_fork_unchecked();
    return true;
  }
  refuse_fork_block( *full_block, check, block_ctrl );
  return true;
}

bool sync_block_writer::push_block(const std::shared_ptr<full_block_type>& full_block, 
  const block_flow_control& block_ctrl,
  uint32_t state_head_block_num,
  block_id_type state_head_block_id,
  const uint32_t skip,
  apply_block_t apply_block_extended,
  pop_block_t pop_block_extended )
{
  if( refuse_block_on_discarded_block( *full_block, block_ctrl ) )
    return false;
  check_merkle_root( *full_block, skip );

  const bool check_signatures = !( skip & database::skip_witness_signature );
  const bool on_head = full_block->get_block_header().previous == state_head_block_id;
  // the state is that of the block it builds on, so the check is the one applying the block makes
  if( check_signatures && on_head && block_ctrl.refuses_mismatched_signature_quietly() &&
      !is_signed_by_named_witness( *full_block ) )
  {
    log_refused_block( *full_block );
    block_ctrl.on_fork_refuse();
    return false;
  }
  // a block on another branch is checked against the state where the branch leaves our chain and the blocks of the
  // branch before it is stored, below the last checkpoint (skip_witness_signature) as well; one whose parent is not
  // stored waits unchecked until it links
  bool unchecked = false;
  // the blocks below it its check lets pass as well, once it is stored
  std::vector< fork_block_check_result::promoted_block > promoted;
  // what its check found of its witness, if it passed
  bool of_other_witness = false;
  // whether its check held it at its height alone, if it did not pass
  bool held = false;
  // a copy of a block stored already (of our chain, maybe) is not checked again, nor refused
  if( !on_head && !_fork_db.is_known_block( full_block->get_block_id() ) )
  {
    const item_ptr parent = _fork_db.fetch_block( full_block->get_block_header().previous, true );
    if( !parent )
      unchecked = true;
    else
    {
      fork_block_check_result check = check_fork_block( *full_block, parent, state_head_block_id );
      if( check.result == fork_block_check_result::verdict::unchecked )
      {
        log_refused_fork_block( *full_block, check );
        unchecked = true;
        held = check.held_at_height;
      }
      else if( check.result != fork_block_check_result::verdict::passed )
      {
        refuse_fork_block( *full_block, check, block_ctrl );
        return false;
      }
      promoted = std::move( check.promoted_blocks );
      of_other_witness = check.of_other_witness;
    }
  }
  _last_fork_block_check.reset();

  std::vector<std::shared_ptr<full_block_type>> blocks;
  // the blocks stored before that linked as the block was stored and passed their check: handed over to be relayed
  // once this push is done, those still stored (one this push applies and fails is not)
  std::vector< item_ptr > linked_blocks;
  BOOST_SCOPE_EXIT( this_, &linked_blocks )
  {
    try
    {
      this_->release_blocks( linked_blocks );
    }
    catch( const fc::exception& e )
    {
      elog( "Failed to hand over linked blocks to be relayed: ${e}", ( "e", e.to_detail_string() ) );
    }
  } BOOST_SCOPE_EXIT_END

  if (true) //if fork checking enabled
  {
    const item_ptr new_head = store_in_fork_db( full_block, block_ctrl, unchecked, of_other_witness, held, state_head_block_id,
                                                &linked_blocks );
    if( !new_head )
    {
      block_ctrl.on_fork_unchecked();
      return false;
    }
    promote_blocks( promoted, linked_blocks );

    // If the new head block is actually older one, the new block is on a shorter fork
    // (or duplicate), so don't validate it.
    if (new_head->get_block_num() <= state_head_block_num)
    {
      if( unchecked )
        block_ctrl.on_fork_unchecked();
      else
        block_ctrl.on_fork_ignore();
      return false;
    }

    //if new_head indirectly builds off the current head_block
    // then there's no fork switch, we're just linking in previously unlinked blocks to the main branch
    for (item_ptr block = new_head; block->get_block_num() > state_head_block_num; )
    {
      blocks.push_back(block->full_block);
      if (block->get_block_num() == 1) //prevent crash backing up to null in for-loop
        break;
      item_ptr prev = block->prev.lock();
      if( !prev )
      {
        // its parent is no longer stored, so the branch can't be followed down to the head
        log_refused_switch( new_head->get_block_id(), new_head->get_block_num(),
                            "block #" + std::to_string( block->get_block_num() ) + " of it builds on a block no longer stored" );
        _fork_db.discard_branch( block->get_block_id(), _fork_db.fetch_block( state_head_block_id, true ), true );
        block_ctrl.on_fork_refuse();
        return false;
      }
      block = std::move( prev );
    }
    //we've found a longer fork, so do a fork switch to pop back to the common block of the two forks
    if (blocks.back()->get_block_header().previous != state_head_block_id)
    {
      ilog("calling switch_forks() from push_block()");
      if( !switch_forks( new_head->get_block_id(), new_head->get_block_num(),
                         skip, &block_ctrl, state_head_block_id, state_head_block_num,
                         apply_block_extended, pop_block_extended ) )
      {
        // the peer may only have relayed the branch, so it is not treated as having sent an invalid block
        block_ctrl.on_fork_refuse();
        return false;
      }
      // a switch that failed above the pushed block ends below new_head
      const item_ptr switched_head = _fork_db.head();
      _app.notify_fork( switched_head->get_block_num(), switched_head->get_block_id().str());
      return true;
    }
  }
  else //fork checking not enabled, just try to push the new block
  {
    blocks.push_back(full_block);
    // even though we've skipped fork db, we still need to notify flow control in proper order
    block_ctrl.on_fork_db_insert();
  }

  //we are building off our head block, try to add the block(s)
  block_ctrl.on_fork_normal();
  for (auto iter = blocks.crbegin(); iter != blocks.crend(); ++iter)
  {
    const bool is_pushed_block = (*iter)->get_block_id() == block_ctrl.get_full_block()->get_block_id();
    // a linked block wasn't checked against the head when it came: its parent wasn't applied yet.  Not matching, it
    // is no failure of the pushed block
    if( check_signatures && !is_pushed_block && !is_signed_by_named_witness( **iter ) )
    {
      log_refused_block( **iter );
      // its parent was applied last
      _fork_db.discard_branch( (*iter)->get_block_id(), _fork_db.fetch_block( (*iter)->get_block_header().previous, true ), true );
      break;
    }
    try
    {
      item_ptr item = _fork_db.fetch_block((*iter)->get_block_id(), true);
      if( blocks.size() > 1 )
        _fork_db.set_head( item );
      apply_block_extended( 
        // if we've linked in a chain of multiple blocks, we need to keep the fork_db's head block in sync
        // with what we're applying.  If we're only appending a single block, the forkdb's head block
        // should already be correct
        *iter,
        skip,
        is_pushed_block ? &block_ctrl : nullptr);
      if( mark_checked( item, skip ) )
      {
        // the pushed block is relayed by whoever pushed it
        if( is_pushed_block )
          _fork_db.mark_released( item->get_block_id() );
        else
          release_blocks( { item } );
      }
    }
    catch (const fc::exception& e)
    {
      elog("Failed to push new block:\n${e}", ("e", e.to_detail_string()));
      // remove the failed block, and every block built on it, from the fork database; its parent was applied last
      _fork_db.discard_branch( (*iter)->get_block_id(), _fork_db.fetch_block( (*iter)->get_block_header().previous, true ),
                               is_lasting_failure( e ) );
      throw;
    }
  }
  return false;
}

uint32_t sync_block_writer::get_last_irreversible_block_num() const
{
  return std::max( _fork_db.get_last_irreversible_block_num(), _db.get_last_irreversible_block_num() );
}

void sync_block_writer::log_refused_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
  const std::string& reason )
{
  if( new_head_block_num != _last_refused_switch_head_num )
  {
    _last_refused_switch_head_num = new_head_block_num;
    ilog( "Not switching to fork ${new_head_block_id} (#${new_head_block_num}): ${reason}; removing its blocks",
          (new_head_block_id)(new_head_block_num)(reason) );
  }
}

bool sync_block_writer::refuse_switch( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
  const block_id_type& first_block_id, const block_id_type& original_head_block_id, const std::string& reason )
{
  log_refused_switch( new_head_block_id, new_head_block_num, reason );
  // fork_database::push_block() may already have made the new branch's tip the head
  _fork_db.discard_branch( first_block_id, _fork_db.fetch_block( original_head_block_id, true ), true );
  return false;
}

bool sync_block_writer::switch_forks( const block_id_type& new_head_block_id, uint32_t new_head_block_num,
  uint32_t skip, const block_flow_control* pushed_block_ctrl,
  const block_id_type original_head_block_id, const uint32_t original_head_block_number,
  apply_block_t apply_block_extended, pop_block_t pop_block_extended )
{
  const auto branches = _fork_db.fetch_branch_from(new_head_block_id, original_head_block_id);
  if( !branches )
  {
    // the lower blocks of the new branch are gone (set_max_size()), so it branches off below the oldest block kept,
    // the last irreversible one; the original branch reaches down to that block, so what is left of the new one
    // is a branch of its own
    item_ptr first_block = _fork_db.fetch_block( new_head_block_id, true );
    for( item_ptr prev = first_block->prev.lock(); prev; prev = prev->prev.lock() )
      first_block = prev;
    return refuse_switch( new_head_block_id, new_head_block_num, first_block->get_block_id(), original_head_block_id,
                          "it branches off below the blocks kept, below the last irreversible block" );
  }
  const auto& [new_branch, old_branch] = *branches;
  const block_id_type common_block_id = new_branch.back()->previous_id();
  const uint32_t common_block_number = new_branch.back()->get_block_num() - 1;

  // checked before anything is popped: the blocks above the common block are popped, and the last irreversible
  // block must not be one of them
  const uint32_t last_irreversible_block_num = get_last_irreversible_block_num();
  if( common_block_number < last_irreversible_block_num )
  {
    return refuse_switch( new_head_block_id, new_head_block_num, new_branch.back()->get_block_id(), original_head_block_id,
                          "it branches off at #" + std::to_string( common_block_number ) + ", below the last irreversible block #" +
                          std::to_string( last_irreversible_block_num ) );
  }

  if( pushed_block_ctrl != nullptr )
    pushed_block_ctrl->on_fork_apply();

  BOOST_SCOPE_EXIT(void) { ilog("Done fork switch"); } BOOST_SCOPE_EXIT_END
  ilog("Switching to fork: ${id}", ("id", new_head_block_id));
  ilog("Before switching, head_block_id is ${original_head_block_id} head_block_number ${original_head_block_number}", (original_head_block_id)(original_head_block_number));

  ilog("Destination branch block ids:");
  std::for_each(new_branch.begin(), new_branch.end(), [](const item_ptr& item) {
    ilog(" - ${id}", ("id", item->get_block_id()));
  });

  ilog(" - common_block_id ${common_block_id} common_block_number ${common_block_number} (block before first block in branch, should be common)", (common_block_id)(common_block_number));

  uint32_t current_head_block_num = original_head_block_number;
  if (old_branch.size())
  {
    ilog("Source branch block ids:");
    std::for_each(old_branch.begin(), old_branch.end(), [](const item_ptr& item) {
      ilog(" - ${id}", ("id", item->get_block_id()));
    });

    // pop blocks until we hit the common ancestor block
    current_head_block_num = pop_block_extended( old_branch.back()->previous_id() );
    ilog("Done popping blocks");
  }

  _db.notify_switch_fork( current_head_block_num );

  // the blocks of the new branch whose producer signature was checked as they were applied, released (once each,
  // see fork_item::release_pending) if they stay applied
  std::vector< item_ptr > checked_blocks;
  bool pushed_block_applied = false;
  // the pushed block, if checked as it was applied; relayed by whoever pushed it, so its release mark is only cleared
  // once it stays applied
  item_ptr checked_pushed_block;
  const auto clear_pushed_block_release_mark = [&]()
  {
    if( checked_pushed_block )
      _fork_db.mark_released( checked_pushed_block->get_block_id() );
  };
  // push all blocks on the new fork
  for (auto ritr = new_branch.crbegin(); ritr != new_branch.crend(); ++ritr)
  {
    ilog("pushing block #${block_num} from new fork, id ${id}", ("block_num", (*ritr)->get_block_num())("id", (*ritr)->get_block_id()));
    // when we are handling block that triggered fork switch, we want to release related promise so P2P
    // can broadcast the block; it should happen even if some other block later causes reversal of the
    // fork switch (the block was good after all)
    const bool is_pushed_block = ( pushed_block_ctrl != nullptr ) && ( ( *ritr )->full_block->get_block_id() == pushed_block_ctrl->get_full_block()->get_block_id() );
    std::shared_ptr<fc::exception> delayed_exception_to_avoid_yield_in_catch;
    try
    {
      if( *ritr )
        _fork_db.set_head( *ritr );
      apply_block_extended( ( *ritr )->full_block,
                            skip,
                            is_pushed_block ? pushed_block_ctrl : nullptr );
      pushed_block_applied = pushed_block_applied || is_pushed_block;
      if( mark_checked( *ritr, skip ) )
      {
        if( is_pushed_block )
          checked_pushed_block = *ritr;
        else
          checked_blocks.push_back( *ritr );
      }
    }
    catch (const fc::exception& e)
    {
      delayed_exception_to_avoid_yield_in_catch = e.dynamic_copy_exception();
    }
    if (delayed_exception_to_avoid_yield_in_catch)
    {
      wlog("exception thrown while switching forks ${e}", ("e", delayed_exception_to_avoid_yield_in_catch->to_detail_string()));

      const item_ptr failed_block = *ritr;
      // a block of another branch other than the pushed one was relayed after the check of its producer alone, so its
      // failure is no failure of the pushed block, nor of whoever relayed that
      const bool refuse_quietly = !is_pushed_block;
      // remove the failed block, and every block built on it (of new_branch or not), from the fork_db: they can't be
      // applied. Its parent was applied last
      _fork_db.discard_branch( failed_block->get_block_id(), _fork_db.fetch_block( failed_block->previous_id(), true ),
                               is_lasting_failure( *delayed_exception_to_avoid_yield_in_catch ) );

      // our fork switch has failed.  That could mean that we are now on a shorter fork than we started on,
      // and we should switch back to the original fork because longer == good.  But it's also possible that
      // the bad block was late in the fork, and even without the bad blocks the new fork is longer so we
      // should stay.  And a third possibility is that the fork is shorter, but one of the blocks on the fork
      // became irreversible, so switching back is no longer an option.  Going back pops down to the common
      // block, which is allowed when the last irreversible block is the common block itself.
      if( get_last_irreversible_block_num() <= common_block_number &&
          _fork_db.get_head()->get_block_num() < original_head_block_number )
      {
        // pop all blocks from the bad fork
        uint32_t new_head_block_num = pop_block_extended( common_block_id );
        ilog(" - reverting to previous chain, done popping blocks");
        _db.notify_switch_fork( new_head_block_num );

        // restore any popped blocks from the good fork
        if (old_branch.size())
        {
          ilog("restoring blocks from original fork");
          for (auto ritr = old_branch.crbegin(); ritr != old_branch.crend(); ++ritr)
          {
            ilog(" - restoring block ${id}", ("id", (*ritr)->get_block_id()));
            if( *ritr )
              _fork_db.set_head( *ritr );
            apply_block_extended( (*ritr)->full_block,
                                  skip,
                                  nullptr );
          }
          ilog("done restoring blocks from original fork");
        }
        // none of them stayed applied; they keep their release mark for a switch that applies them again
        checked_blocks.clear();
        checked_pushed_block.reset();
        pushed_block_applied = false;
      }
      refresh_fork_block_kinds( common_block_number );
      release_blocks( checked_blocks );
      if( refuse_quietly )
      {
        // as in a linked run, a block above the pushed one that fails doesn't undo the pushed block
        if( pushed_block_applied )
        {
          clear_pushed_block_release_mark();
          return true;
        }
        log_refused_switch( new_head_block_id, new_head_block_num,
                            "its block #" + std::to_string( failed_block->get_block_num() ) + ", stored before, failed" );
        return false;
      }
      delayed_exception_to_avoid_yield_in_catch->dynamic_rethrow_exception();
    }
  }
  ilog("done pushing blocks from new fork");
  refresh_fork_block_kinds( common_block_number );
  release_blocks( checked_blocks );
  clear_pushed_block_release_mark();
  return true;
} // switch_forks

std::optional<block_write_i::new_last_irreversible_block_t> 
sync_block_writer::find_new_last_irreversible_block(
  const std::vector<const witness_object*>& scheduled_witness_objects,
  const std::map<account_name_type, block_id_type>& last_fast_approved_block_by_witness,
  const unsigned witnesses_required_for_irreversiblity,
  const uint32_t old_last_irreversible ) const
{
  new_last_irreversible_block_t result;
  // during our search for a new irreversible block, if we find a
  // candidate better than the current last_irreversible_block,
  // store it here:
  item_ptr new_last_irreversible_block;
  item_ptr new_head_block;

  // for each witness in the upcoming schedule, they may (and likely will) have voted on blocks
  // both by sending fast-confirm transactions and by generating blocks that implicitly vote on
  // other blocks by building off of them.  we only care about the highest block number they
  // have "voted" for, regardless of method.  If they fast-confirm one block, then generate
  // a block with a higher block_num, we'll say they voted for the higher block number; the one
  // they generated.
  // create a map of each block_id that was the best vote for at least one witness, mapped
  // to the number of witnesses directly voting for it
  // start with the fast-confirms broadcast by each witness
  const std::map<account_name_type, block_id_type> last_block_generated_by_witness = 
    _fork_db.get_last_block_generated_by_each_witness();
  std::map<block_id_type, uint32_t> number_of_approvals_by_block_id;
  for (const witness_object* witness_obj : scheduled_witness_objects)
  {
    const auto fast_approval_iter = last_fast_approved_block_by_witness.find(witness_obj->owner);
    const auto last_block_iter = last_block_generated_by_witness.find(witness_obj->owner);
    std::optional<block_id_type> best_block_id_for_this_witness;
    if (fast_approval_iter != last_fast_approved_block_by_witness.end())
    {
      // a vote for a block we don't hold (yet) is not counted below, so it must not take the place of the witness's
      // produced block, which is
      const bool approved_block_is_known = (bool)_fork_db.fetch_block(fast_approval_iter->second, true /* linked blocks only */);
      if (last_block_iter != last_block_generated_by_witness.end()) // they have cast a fast-confirm vote and produced a block, choose the most recent
        best_block_id_for_this_witness = approved_block_is_known &&
                                         block_header::num_from_id(fast_approval_iter->second) > block_header::num_from_id(last_block_iter->second) ?
                                         fast_approval_iter->second : last_block_iter->second;
      else // no generated blocks, but they have cast votes
        best_block_id_for_this_witness = fast_approval_iter->second;
    }
    else if (last_block_iter != last_block_generated_by_witness.end()) // they produced a block, but have not cast any votes
      best_block_id_for_this_witness = last_block_iter->second;
    if (best_block_id_for_this_witness)
      ++number_of_approvals_by_block_id[*best_block_id_for_this_witness];
  }

  // walk over each fork in the forkdb
  std::vector<item_ptr> heads = _fork_db.fetch_heads();
  for (const item_ptr& possible_head : heads)
  {
    // dlog("Considering possible head ${block_id}", ("block_id", possible_head->get_block_id()));
    // keep track of all witnesses approving this block
    uint32_t number_of_witnesses_approving_this_block = 0;
    item_ptr this_block = possible_head;

    // walk backwards over blocks on this fork
    while (this_block &&
           this_block->get_block_num() > old_last_irreversible &&
           (!new_last_irreversible_block || // we don't yet have a candidate
            this_block == new_last_irreversible_block || // this is our candidate, but we're coming at it from a different fork
            this_block->get_block_num() > new_last_irreversible_block->get_block_num())) // it's a higher block number than our current candidate
    {
      // dlog("Considering block ${block_id}", ("block_id", this_block->get_block_id()));
      number_of_witnesses_approving_this_block += number_of_approvals_by_block_id[this_block->get_block_id()];
      // dlog("Has ${number_of_witnesses_approving_this_block} witnesses approving", (number_of_witnesses_approving_this_block));

      if (number_of_witnesses_approving_this_block >= witnesses_required_for_irreversiblity)
      {
        // dlog("Block ${num} can be made irreversible, ${number_of_witnesses_approving_this_block} witnesses approve it",
        //      ("num", this_block->get_block_num())(number_of_witnesses_approving_this_block));
        // of heads of equal height, the first one (by block id, which whoever produced the block chose) wins,
        // unless it is unchecked and this one isn't: switching to it can fail at its very block
        if (!new_last_irreversible_block ||
            possible_head->get_block_num() > new_head_block->get_block_num() ||
            (possible_head->get_block_num() == new_head_block->get_block_num() &&
             new_head_block->unchecked && !possible_head->unchecked))
        {
          new_head_block = possible_head;
          new_last_irreversible_block = this_block;
          result.new_head_block = possible_head->full_block;
          result.new_last_irreversible_block_num = new_last_irreversible_block->get_block_num();
        }
        break;
      }
      else
      {
        // dlog("Can't make block ${num} irreversible, only ${witnesses_approving_this_block} out of a required ${witnesses_required_for_irreversiblity} approve it",
        //      ("num", this_block->get_block_num())(number_of_witnesses_approving_this_block)(witnesses_required_for_irreversiblity));
      }
      this_block = this_block->prev.lock();
    }
  }

  if (!new_last_irreversible_block)
  {
    // dlog("Leaving update_last_irreversible_block without making any new blocks irreversible");
    return std::optional<new_last_irreversible_block_t>();
  }

  // dlog("Found a new last irreversible block: ${new_last_irreversible_block_num}", ("new_last_irreversible_block_num", new_last_irreversible_block->get_block_num()));
  const item_ptr main_branch_block = 
    _fork_db.fetch_block_on_main_branch_by_number(new_last_irreversible_block->get_block_num());

  result.found_on_another_fork = ( new_last_irreversible_block != main_branch_block );

  return std::optional< new_last_irreversible_block_t >( result );
} // find_new_last_irreversible_block

void sync_block_writer::on_reindex_start()
{
  _fork_db.reset(); // override effect of fork_db.start_block() call in open()
}

void sync_block_writer::on_reindex_end( const std::shared_ptr<full_block_type>& end_block )
{
  _fork_db.start_block( end_block );
}

void sync_block_writer::on_state_independent_data_initialized()
{
  // Get fork db in sync with block log.
  auto head = _block_storage.head_block();
  if( head )
    _fork_db.start_block( head );
}

void sync_block_writer::close()
{
  _fork_db.reset();
}

} } //hive::chain
