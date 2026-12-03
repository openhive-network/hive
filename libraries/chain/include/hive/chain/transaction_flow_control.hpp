#pragma once
#include <hive/chain/full_transaction.hpp>

#include <fc/time.hpp>
#include <fc/thread/future.hpp>

#include <boost/thread/future.hpp>

#include <string>

namespace appbase {
  class application;
}

namespace hive { namespace chain {

/**
 * Wrapper for full_transaction to control transaction processing (and possibly collect statistics).
 * Covers differences in handling when transaction is coming from p2p/API or from colony plugin.
 */
class transaction_flow_control
{
public:
  explicit transaction_flow_control( const std::shared_ptr<full_transaction_type>& _tx ) : tx( _tx ) {}
  virtual ~transaction_flow_control() {}

  typedef fc::static_variant<std::shared_ptr<boost::promise<void>>, fc::promise<void>::ptr> promise_ptr;
  void attach_promise( promise_ptr _p ) { prom_ptr = _p; }

  void on_failure( const fc::exception& ex ) { except = ex.dynamic_copy_exception(); }
  virtual void on_worker_done( appbase::application& app ) const;

  // set by the writer thread for a transaction accepted but not worth relaying (it was ignored, or landed too far back
  // in pending, see database::is_worth_relaying())
  void set_relay( bool _relay ) { relay = _relay; }
  // whether the transaction is relayed only when should_relay(), so that one not worth relaying yet is held in pending
  // and released later (database::relay_or_hold()); one broadcast anyway is counted as relayed instead
  virtual bool can_be_held() const { return false; }

  // set by the writer thread for a fast-confirm it ignored rather than recorded (database::process_fast_confirm_transaction()):
  // it changes nothing, and is neither relayed nor counted as accepted
  void set_ignored() { ignored = true; }
  bool was_ignored() const { return ignored; }

  // who handed the transaction over: the peer that delivered it, or empty for one submitted locally (API, plugins).
  // The chain plugin bounds each sender's fast-confirms in the writer's fast-confirm lane
  void set_sender( std::string _sender ) { sender = std::move( _sender ); }
  const std::string& get_sender() const { return sender; }

  // set by chain_plugin::accept_transaction() for a transaction a local caller (an API) submitted and waits for: a
  // fast-confirm of it that the chain ignores is checked in full, so the caller is told what is wrong with it.  The
  // sender says nothing about that
  void set_submitted_by_api() { submitted_by_api = true; }
  bool was_submitted_by_api() const { return submitted_by_api; }

  const std::shared_ptr<full_transaction_type>& get_full_transaction() const { return tx; }
  const fc::exception_ptr& get_exception() const { return except; }
  bool should_relay() const { return relay; }
  void rethrow_if_exception() const { if( except ) except->dynamic_rethrow_exception(); }

private:
  std::shared_ptr<full_transaction_type> tx;
  promise_ptr                            prom_ptr;
  fc::exception_ptr                      except;
  std::string                            sender;
  bool                                   relay = true;
  bool                                   ignored = false;
  bool                                   submitted_by_api = false;
};

} } // hive::chain
