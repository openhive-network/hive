#pragma once

#include <hive/chain/database.hpp>
#include <hive/chain/block_flow_control.hpp>
#include <boost/scope_exit.hpp>

/*
  * This file provides with() functions which modify the database
  * temporarily, then restore it.  These functions are mostly internal
  * implementation detail of the database.
  *
  * Essentially, we want to be able to use "finally" to restore the
  * database regardless of whether an exception is thrown or not, but there
  * is no "finally" in C++.  Instead, C++ requires us to create a struct
  * and put the finally block in a destructor.  Aagh!
  */

namespace hive { namespace chain { namespace detail {
/**
  * Class used to help the with_skip_flags implementation.
  * It must be defined in this header because it must be
  * available to the with_skip_flags implementation,
  * which is a template and therefore must also be defined
  * in this header.
  */
struct skip_flags_restorer
{
  skip_flags_restorer( database& db )
    : _db( db ), _old_skip_flags( _db.get_node_skip_flags() )
  {}

  ~skip_flags_restorer()
  {
    _db.set_node_skip_flags( _old_skip_flags );
  }

  database& _db;
  uint32_t _old_skip_flags;      // initialized in ctor
};

/**
  * Set the skip_flags to the given value, call callback,
  * then reset skip_flags to their previous value after
  * callback is done.
  */
template< typename Lambda >
void with_skip_flags(
  database& db,
  uint32_t skip_flags,
  Lambda callback )
{
  skip_flags_restorer restorer( db );
  db.set_node_skip_flags( skip_flags );
  callback();
  return;
}

/**
  * Class used to help the without_pending_transactions
  * implementation.
  *
  * TODO:  Change the name of this class to better reflect the fact
  * that it restores popped transactions as well as pending transactions.
  */
struct pending_transactions_restorer
{
  pending_transactions_restorer( database& db, const block_flow_control& block_ctrl, std::vector<std::shared_ptr<full_transaction_type>>&& pending_transactions )
    : _db(db), _block_ctrl( block_ctrl ), _pending_transactions( std::move(pending_transactions) ),
      _held_transactions( std::move( db._held_tx ) )
  {
    _db.clear_pending();
  }

  ~pending_transactions_restorer()
  {
    auto head_block_time = _db.head_block_time();
    bool pending_condition = _db._pending_tx.size() > 0 || _db._pending_tx_size > 0;
    if( pending_condition )
    {
      elog( "NOTIFYALERT! ${x} transactions in pending (size ${s}) when there should be none (example tx: ${tx})",
        ( "x", _db._pending_tx.size() )( "s", _db._pending_tx_size )( "tx", _db._pending_tx.front()->get_transaction() ) );
#ifdef USE_ALTERNATE_CHAIN_ID
      std::abort(); // bad things happened, terminate the app
#endif
      _db._pending_tx.clear();
      _db._pending_tx_size = 0;
      _db._pending_tx_relayed_size = 0;
      _db._held_tx.clear();
      _db._pending_tx_index.clear();
      _db._pending_tx_custom_op_count.clear();
    }
    _db._pending_tx.reserve( _db._popped_tx.size() + _pending_transactions.size() );

    [[maybe_unused]] auto start = fc::time_point::now();
#if !defined IS_TEST_NET
    bool in_sync = ( start - _block_ctrl.get_block_timestamp() ) < HIVE_UP_TO_DATE_MARGIN__PENDING_TXS;
#else
    bool in_sync = true;
#endif
    bool apply_trxs = in_sync;
    uint32_t known_txs = 0;
    uint32_t applied_txs = 0;
    uint32_t postponed_txs = 0;
    uint32_t expired_txs = 0;
    uint32_t failed_txs = 0;
    uint32_t dropped_txs = 0;
    bool stop = false;
    // _held_transactions are in their order in _pending_transactions, so the next one is either the transaction at
    // hand or still to come
    auto next_held = _held_transactions.begin();
    // the held transactions kept by applying them, which come before the ones kept by postponing them (once the
    // pass postpones, it postpones the rest): only these are known to be still valid and not in a block yet
    size_t validated_held_txs = 0;

    auto handle_tx = [&](const std::shared_ptr<full_transaction_type>& full_transaction, bool was_pending)
    {
      const bool held = was_pending && next_held != _held_transactions.end() && *next_held == full_transaction;
      if( held )
        ++next_held;
      const auto keep_held = [&]()
      {
        if( held )
        {
          _db._held_tx.push_back( full_transaction );
          _db._pending_tx_relayed_size -= full_transaction->get_transaction_size();
        }
      };
      if( apply_trxs && _db._pending_tx_execution_limit && fc::time_point::now() - start >= *_db._pending_tx_execution_limit )
        apply_trxs = false;

      if( apply_trxs )
      {
        try
        {
          if( full_transaction->get_runtime_expiration() <= head_block_time )
          {
            ++expired_txs;
          }
          else if( _db.is_known_transaction( full_transaction->get_transaction_id() ) )
          {
            ++known_txs; // transaction already part of block
          }
          else
          {
            // since push_transaction() takes a signed_transaction,
            // the operation_results field will be ignored.
            _db._push_transaction( full_transaction );
            keep_held();
            if( held )
              ++validated_held_txs;
            ++applied_txs;
          }
        }
        catch( const not_enough_rc_exception& e )
        {
          ++failed_txs;
        }
        catch( const transaction_check_exception& e )
        {
          dlog("Pending transaction became invalid after switching to block ${b} ${n} ${t}",
               ("b", _db.head_block_id())("n", _db.head_block_num())("t", _db.head_block_time()));
          dlog("The invalid transaction caused exception ${e}", ("e", e.to_detail_string()));
          dlog("${tx}", ("tx", full_transaction->get_transaction()));
          ++failed_txs;
        }
        catch( const fc::exception& e )
        {
          /*
          dlog( "Pending transaction became invalid after switching to block ${b} ${n} ${t}",
            ("b", _db.head_block_id())("n", _db.head_block_num())("t", _db.head_block_time()) );
          dlog( "The invalid pending transaction caused exception ${e}", ("e", e.to_detail_string() ) );
          dlog( "${t}", ( "t", full_transaction->get_transaction() ) );
          */
          ++failed_txs;
        }
      }
      else
      {
        if( _db._pending_tx_size >= _db._max_mempool_size )
        {
          stop = true; // too many transactions in mempool - stop rewriting postponed transactions and just drop them
        }
        else
        {
          _db._pending_tx.emplace_back(full_transaction);
          _db._pending_tx_size += full_transaction->get_transaction_size();
          _db._pending_tx_relayed_size += full_transaction->get_transaction_size();
          keep_held();
          // NOTE: while recording all postponed in _pending_tx_index would slow us down in a minor
          // way (another 200-300ms per 1M transactions which would already likely exceed flood limits)
          // checking against known transactions from blocks could be too slow (because they can be
          // a lot more numerous, especially with big blocks and 1 day expiration limit)
          ++postponed_txs;
        }
      }
    };

    uint32_t skip = _db.get_node_skip_flags()
      | database::skip_validate
      | database::skip_transaction_signatures
      | database::skip_transaction_dupe_check;
      //1. operations once validated cannot become invalid;
      //2. signatures might become invalid if transaction that changes keys happens to arrive in some
      //block in different order than when pending transaction became pending, however for that super
      //rare case there is no point in wasting time verifying authority all the time - it will be
      //verified by witness during block production;
      //3. there is no point in skipping tapos check - it is cheap and might let us drop transactions
      //from pending in case of fork (maybe we should not skip it only when _popped_tx is not empty?);
      //4. transactions can become invalid due to RC - either other transaction of the same payer drained
      //RC so next one is no longer affordable or costs were pushed upward by other payers - the latter
      //rarely happens unless payer is running on fumes but can happen a lot when pools are almost empty
      //(mostly in flood scenarios; note that new account token pool is frequently drained)
      //5. duplication check is performed in _push_transaction regardless of skip flags, but the flag
      //prevents transaction_index being filled with data on pending transactions - we have separate
      //in-memory index for that

    with_skip_flags( _db, skip, [&]()
    {
      BOOST_SCOPE_EXIT( &_db ) { _db.clear_tx_status(); } BOOST_SCOPE_EXIT_END
      _db.set_tx_status( database::TX_STATUS_PENDING );

      for( auto& tx : _db._popped_tx )
      {
        if( stop )
          break;
        handle_tx( tx, false );
      }
      auto pending = _pending_transactions.begin();
      for( ; pending != _pending_transactions.end() && !stop; ++pending )
        handle_tx( *pending, true );
      // the trim dropped the rest, held ones included
      for( ; pending != _pending_transactions.end() && next_held != _held_transactions.end(); ++pending )
        if( *next_held == *pending )
          ++next_held;
      dropped_txs = _db._popped_tx.size() + _pending_transactions.size() - ( known_txs + applied_txs + postponed_txs + expired_txs + failed_txs );
      _db._popped_tx.clear();
    } );
    if( next_held != _held_transactions.end() )
    {
      // the held transactions were not a subsequence of pending: the ones from the first unmatched on were taken
      // for relayed, without having been advertised
      elog( "NOTIFYALERT! ${x} of ${n} held transactions not found in their order in pending (first unmatched: ${tx})",
        ( "x", _held_transactions.end() - next_held )( "n", _held_transactions.size() )( "tx", ( *next_held )->get_transaction_id() ) );
      assert( false && "held transactions out of their order in pending" );
    }
    _db.report_unreleased_held_transactions( _held_transactions );
    const size_t released_txs = _db.release_held_transactions( validated_held_txs );

    _block_ctrl.on_end_of_processing( expired_txs, failed_txs, applied_txs, postponed_txs, dropped_txs, _db._pending_tx_size, _db.get_last_irreversible_block_num() );
    if( in_sync && ( postponed_txs || expired_txs ) )
    {
      wlog("Postponed ${postponed_txs} pending transactions. ${applied_txs} were applied. ${expired_txs} expired.",
           (postponed_txs)(applied_txs)(expired_txs));
    }
    if( in_sync && ( released_txs || !_db._held_tx.empty() ) )
    {
      ilog("Released ${released_txs} held pending transactions, still holding ${held_txs} (${held_size} bytes) behind ${relayed_size} bytes relayed.",
           (released_txs)("held_txs", _db._held_tx.size())("held_size", _db._pending_tx_size - _db._pending_tx_relayed_size)
           ("relayed_size", _db._pending_tx_relayed_size));
    }
  }

  database& _db;
  const block_flow_control& _block_ctrl;
  std::vector<std::shared_ptr<full_transaction_type>> _pending_transactions;
  std::deque<std::shared_ptr<full_transaction_type>> _held_transactions;
};

/**
  * Empty pending_transactions, call callback,
  * then reset pending_transactions after callback is done.
  *
  * Pending transactions which no longer validate will be culled.
  */
template<typename Lambda>
void without_pending_transactions(database& db,
                                  const block_flow_control& block_ctrl,
                                  Lambda callback)
{
  pending_transactions_restorer restorer( db, block_ctrl, std::move( db._pending_tx ) );
  callback();
}

} } } // hive::chain::detail
