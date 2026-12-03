#pragma once

#include <boost/signals2/signal.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

namespace hive { namespace utilities {

template< typename Signature >
class notification_dispatcher;

/**
  * Calls handlers in group order, like a boost::signals2::signal whose slots are all connected with
  * a group, but emitting is a plain loop over an immutable handler list: no mutex, slot list copy or
  * slot call iterator per emit. Meant for notifications emitted for every operation or transaction.
  *
  * Order and exceptions match boost::signals2: handlers run by ascending group, in connection order
  * within a group, and an exception thrown by a handler leaves the emit at once, skipping the rest.
  *
  * connect() returns an ordinary boost::signals2::connection (taken from an internal signal that is
  * never emitted), so callers keep using signal_connection_ptr and disconnect_signal(). Disconnecting
  * releases that slot, which marks the handler disconnected. A handler whose connection is blocked
  * (boost::signals2::shared_connection_block) is skipped until it is unblocked, as with signals2. The
  * blocked state is read through connection::blocked(), which takes no mutex: a weak_ptr lock and
  * release of the connection body plus one atomic load, a few ns per connected handler per emit.
  *
  * Connecting and disconnecting are safe while another thread emits:
  * - connect() publishes a new handler list; an emit already running finishes on the list it
  *   started with, so the new handler is called from the next emit on,
  * - disconnecting only clears the handler's flag; an emit already inside the handler finishes it,
  *   and later calls to it are skipped. The handler (with whatever it captured) is not destroyed
  *   until the dispatcher is, since an emit may still be running it. Handler lists replaced by
  *   connect() are kept until then for the same reason - connects only happen on plugin startup,
  *   so they stay few.
  * Blocking and unblocking are exact when done on the emitting thread between emits. Unlike signals2,
  * an emit does not hold the connection's mutex while reading the blocked state, so a block() on
  * another thread during an emit is an unsynchronized read of it (as connection::blocked() is): that
  * emit sees the handler either blocked or not.
  */
template< typename... Args >
class notification_dispatcher< void( Args... ) >
{
  public:
    using handler_t = std::function< void( Args... ) >;

    notification_dispatcher() = default;
    notification_dispatcher( const notification_dispatcher& ) = delete;
    notification_dispatcher& operator=( const notification_dispatcher& ) = delete;

    template< typename F >
    boost::signals2::connection connect( int32_t group, F&& func )
    {
      auto entry = std::make_shared< handler_entry >( group, handler_t( std::forward< F >( func ) ) );
      // shared by all copies signals2 makes of the slot, so the flag is cleared once the slot is released
      auto guard = std::make_shared< disconnect_guard >( entry );

      std::lock_guard< std::mutex > lock( _lifecycle_mutex );
      boost::signals2::connection connection = _registry.connect( [guard](){} );
      entry->connection = connection;

      auto next = std::make_unique< handler_list >();
      if( const handler_list* current = _current.load( std::memory_order_relaxed ) )
      {
        next->reserve( current->size() + 1 );
        std::copy_if( current->begin(), current->end(), std::back_inserter( *next ),
          []( const std::shared_ptr< handler_entry >& e ) { return e->connected.load( std::memory_order_relaxed ); } );
      }
      auto position = std::upper_bound( next->begin(), next->end(), group,
        []( int32_t g, const std::shared_ptr< handler_entry >& e ) { return g < e->group; } );
      next->insert( position, std::move( entry ) );

      _current.store( next.get(), std::memory_order_release );
      _handler_lists.push_back( std::move( next ) );
      return connection;
    }

    void operator()( Args... args ) const
    {
      const handler_list* handlers = _current.load( std::memory_order_acquire );
      if( handlers == nullptr )
        return;
      for( const auto& entry : *handlers )
        if( entry->connected.load( std::memory_order_acquire ) && !entry->connection.blocked() )
          entry->func( args... );
    }

  private:
    struct handler_entry
    {
      handler_entry( int32_t g, handler_t&& f ) : group( g ), func( std::move( f ) ) {}

      const int32_t     group;
      const handler_t   func;
      std::atomic_bool  connected{ true };
      // holds the connection body weakly, so it does not keep the slot (and the guard holding this entry) alive
      boost::signals2::connection connection;
    };

    struct disconnect_guard
    {
      explicit disconnect_guard( std::shared_ptr< handler_entry > e ) : entry( std::move( e ) ) {}
      ~disconnect_guard() { entry->connected.store( false, std::memory_order_release ); }

      std::shared_ptr< handler_entry > entry;
    };

    using handler_list = std::vector< std::shared_ptr< handler_entry > >;

    std::atomic< const handler_list* >              _current{ nullptr };
    std::vector< std::unique_ptr< handler_list > >  _handler_lists;
    std::mutex                                      _lifecycle_mutex;
    boost::signals2::signal< void() >               _registry;
};

} } // hive::utilities
