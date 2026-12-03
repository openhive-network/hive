#pragma once

#include <boost/interprocess/managed_mapped_file.hpp>
#include <boost/interprocess/containers/map.hpp>
#include <boost/interprocess/containers/set.hpp>
#include <boost/interprocess/containers/flat_map.hpp>
#include <boost/interprocess/containers/deque.hpp>
#include <boost/interprocess/containers/string.hpp>
#include <boost/interprocess/allocators/allocator.hpp>
#include <boost/interprocess/sync/interprocess_sharable_mutex.hpp>
#include <boost/interprocess/sync/sharable_lock.hpp>
#include <boost/interprocess/sync/file_lock.hpp>

#include <boost/any.hpp>
#include <boost/chrono.hpp>
#include <boost/config.hpp>
#include <boost/core/demangle.hpp>
#include <boost/filesystem.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/thread.hpp>
#include <boost/throw_exception.hpp>

#include <chainbase/allocators.hpp>
#include <chainbase/container_layout.hpp>
#include <chainbase/id_table.hpp>
#include <chainbase/index_key_snapshot.hpp>
#include <chainbase/state_snapshot_support.hpp>
#include <chainbase/util/object.hpp>
#include <chainbase/util/object_id.hpp>

#include <fc/exception/exception.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <typeindex>
#include <typeinfo>

#ifndef CHAINBASE_NUM_RW_LOCKS
  #define CHAINBASE_NUM_RW_LOCKS 10
#endif

#ifdef CHAINBASE_CHECK_LOCKING
  #define CHAINBASE_REQUIRE_READ_LOCK(m, t) require_read_lock(m, typeid(t).name())
  #define CHAINBASE_REQUIRE_WRITE_LOCK(m, t) require_write_lock(m, typeid(t).name())
#else
  #define CHAINBASE_REQUIRE_READ_LOCK(m, t)
  #define CHAINBASE_REQUIRE_WRITE_LOCK(m, t)
#endif

//redirect exceptions from chainbase to the same place as the one from FC_ASSERT
#define CHAINBASE_THROW_EXCEPTION( exception )                     \
  do {                                                             \
    auto ex = exception;                                           \
    if( fc::enable_record_assert_trip )                            \
      fc::record_assert_trip( __FILE__, __LINE__, ex.what(), "" ); \
    BOOST_THROW_EXCEPTION( ex );                                   \
  } while( false )

namespace helpers
{
  struct environment_extension_resources
  {
    using t_plugins = std::set< std::string >;
    using logger_type = std::function< void( const std::string& ) >;

    const std::string&   version_info;
    const t_plugins      plugins;

    logger_type          logger;

    environment_extension_resources( const std::string& _version_info, t_plugins&& _plugins, logger_type&& _logger )
                      : version_info( _version_info ), plugins( _plugins ), logger( _logger )
    {
    }

  };

  struct index_statistic_info
  {
    std::string _value_type_name;
    size_t      _item_count = 0;
    size_t      _item_sizeof = 0;
    /// Additional (ie dynamic container) allocations held in stored items
    size_t      _item_additional_allocation = 0;
    /// Additional memory used for container internal structures (like tree nodes).
    size_t      _additional_container_allocation = 0;
  };

  template <class IndexType>
  void gather_index_static_data(const IndexType& index, index_statistic_info* info)
  {
#if BOOST_VERSION >= 107400
#define MULTIINDEX_NODE_TYPE final_node_type
#else
#define MULTIINDEX_NODE_TYPE node_type
#endif
    static_assert( sizeof( typename IndexType::MULTIINDEX_NODE_TYPE ) >= sizeof( typename IndexType::value_type ) );

    info->_value_type_name = boost::core::demangle(typeid(typename IndexType::value_type).name());
    info->_item_count = index.size();
    info->_item_sizeof = sizeof(typename IndexType::value_type);
    info->_item_additional_allocation = 0;
    size_t pureNodeSize = sizeof(typename IndexType::MULTIINDEX_NODE_TYPE) -
      sizeof(typename IndexType::value_type);
    info->_additional_container_allocation = info->_item_count*pureNodeSize;
//  chainbase::multi_index_allocator< typename IndexType::MULTIINDEX_NODE_TYPE,
//    decltype( index.get_allocator() )::block_size > a( index.get_allocator() );
// ABW: above allows access to static blocks_??_count data inside allocator type associated with 'index'
  }

  class index_statistic_provider
  {
  public:

    template < class IndexType >
    index_statistic_info gather_statistics( const IndexType& index, bool onlyStaticInfo,
      typename std::enable_if_t< not IndexType::value_type::has_dynamic_alloc_t::value >* = nullptr ) const
    {
      index_statistic_info info;
      gather_index_static_data( index, &info );
      return info;
    }

    template < class IndexType >
    index_statistic_info gather_statistics( const IndexType& index, bool onlyStaticInfo,
      typename std::enable_if_t< IndexType::value_type::has_dynamic_alloc_t::value >* = nullptr ) const
    {
      index_statistic_info info;
      gather_index_static_data( index, &info );

      if( not onlyStaticInfo )
        for( const auto& o : index )
          info._item_additional_allocation += o.get_dynamic_alloc();

      return info;
    }
  };

} /// namespace helpers

namespace chainbase {

  namespace bip = boost::interprocess;
  namespace bfs = boost::filesystem;
  using std::unique_ptr;
  using std::vector;
  using helpers::get_allocator_helper_t;

  struct strcmp_less
  {
    bool operator()( const shared_string& a, const shared_string& b )const
    {
      return less( a.c_str(), b.c_str() );
    }

    bool operator()( const shared_string& a, const std::string& b )const
    {
      return less( a.c_str(), b.c_str() );
    }

    bool operator()( const std::string& a, const shared_string& b )const
    {
      return less( a.c_str(), b.c_str() );
    }

    private:
      inline bool less( const char* a, const char* b )const
      {
        return std::strcmp( a, b ) < 0;
      }
  };

  // SFINAE trait: detects if a type has check_on_remove() method.
  // Used by generic_index::remove()/erase() to call object-specific invariant
  // checks (e.g. non-empty balance detection) on explicit removal, while allowing
  // silent destruction during undo, squash or database shutdown.
  template<typename T, typename = void>
  struct needs_remove_check : std::false_type {};

  template<typename T>
  struct needs_remove_check<T, std::void_t<decltype(std::declval<const T&>().check_on_remove())>>
    : std::true_type {};

  class int_incrementer
  {
  public:
    int_incrementer(std::atomic<int32_t>& target, const char* const lock_type, uint32_t lock_serial_number) :
      _target(target),
      _start_locking(fc::time_point::now()),
      _lock_type(lock_type),
      _lock_serial_number(lock_serial_number)
    {
      _target.fetch_add(1, std::memory_order_relaxed);
    }
    ~int_incrementer()
    {
      _target.fetch_sub(1, std::memory_order_relaxed);
      fc::microseconds lock_duration = fc::time_point::now() - _start_locking;
      fc_dlog(fc::logger::get("chainlock"), "Took ${held}us to get and release chainbase ${_lock_type} lock (#${_lock_serial_number})", ("held", lock_duration.count())(_lock_type)(_lock_serial_number));
    }
    int32_t get() const { return _target; }

  private:
    std::atomic<int32_t>& _target;
    fc::time_point _start_locking;
    const char* const _lock_type; // will be either "read" or "write"
    uint32_t _lock_serial_number; // allows us to associate the "locking" log with the "releasing" log
  };

  class index_extension
  {
  public:
    index_extension() {}
    virtual ~index_extension() {}
  };

  typedef std::vector< std::shared_ptr< index_extension > > index_extensions;

  class abstract_index
  {
  public:
    typedef helpers::index_statistic_info statistic_info;

    abstract_index( void* i ):_idx_ptr(i){}
    virtual ~abstract_index(){}
    virtual void     set_revision( int64_t revision ) = 0;
    virtual void     start_undo_session() = 0;

    virtual int64_t  revision()const = 0;
    virtual void     undo( bool keep_alive = false )const = 0;
    virtual void     squash( bool keep_alive = false )const = 0;
    virtual void     commit( int64_t revision )const = 0;
    virtual void     undo_all()const = 0;
    virtual uint32_t type_id()const = 0;

    virtual statistic_info get_statistics() const = 0;
    virtual size_t size() const = 0;
    virtual void clear() = 0;

    virtual void dump_snapshot( snapshot_writer& writer ) const = 0;
    virtual void load_snapshot( snapshot_reader& reader ) = 0;

    void add_index_extension( std::shared_ptr< index_extension > ext ) { _extensions.push_back( ext ); }
    const index_extensions& get_index_extensions()const { return _extensions; }
    void* get()const { return _idx_ptr; }

    /// Number of undo()/undo_all() calls that could have changed contents of the index (not persistent).
    uint64_t get_undo_change_count()const { return _undo_change_count; }
  protected:
    void*              _idx_ptr;
    mutable uint64_t   _undo_change_count = 0;
  private:
    index_extensions   _extensions;
  };

  /**
    *  The value_type stored in the multiindex container must have a integer field accessible through
    *  constant function 'get_id'.  This will be the primary key and it will be assigned and managed by generic_index.
    *  Lookups by id and walks in id order (objects_by_id(), snapshots) go through the id table, so the container needs
    *  an ordered by_id index only when its users search or iterate it directly.
    *
    *  Additionally, the constructor for value_type must take an allocator
    */
  template<typename MultiIndexType>
  class generic_index
  {
    private:
      std::string get_type_name() const
      {
        return boost::core::demangle( typeid( typename index_type::value_type ).name() );
      }

    public:
      typedef MultiIndexType                                        index_type;
      typedef typename index_type::value_type                       value_type;
      typedef typename value_type::id_type                          id_type;
      typedef allocator< generic_index >                            allocator_type;
      /// Kept next to the container and recorded with it (see database::add_index_helper).
      typedef chainbase::id_table< value_type >                     id_table_type;

    private:
      typedef index_keys::index_key_snapshot< value_type, index_type > key_snapshot;

    public:
      struct undo_state
      {
        typedef undo_allocator_carrier< std::pair<const id_type, value_type> > id_value_allocator_type;
        typedef undo_allocator_carrier< id_type >                              id_allocator_type;

        undo_state( generic_index& index )
        : old_values( id_value_allocator_type( index._shared_undo_object_allocator ) ),
          removed_values( id_value_allocator_type( index._shared_undo_object_allocator ) ),
          new_ids( id_allocator_type( index._shared_undo_id_allocator ) )
        {}

        typedef t_map< id_type, value_type, std::less<id_type>, id_value_allocator_type > id_value_type_map;
        typedef t_set< id_type, std::less<id_type>, id_allocator_type >                   id_type_set;

        id_value_type_map            old_values;
        id_value_type_map            removed_values;
        id_type_set                  new_ids;
        id_type                      old_next_id = id_type( 0 );
        int64_t                      revision = 0;
      };

      template <typename Allocator>
      generic_index( const Allocator& a, bfs::path p )
      : _stack( get_allocator_helper_t<value_type>::get_generic_allocator(a) ),
        _shared_undo_object_allocator( a ),
        _shared_undo_id_allocator( a ),
        _indices( a, p ),
        _by_id( typename id_table_type::allocator_type( get_allocator_helper_t<value_type>::get_generic_allocator(a) ) ),
        _size_of_value_type( sizeof(value_type) ),
        _size_of_this(sizeof(*this)) {}

      template <typename Allocator>
      generic_index( const Allocator& a )
      : _stack( get_allocator_helper_t<value_type>::get_generic_allocator(a) ),
        _shared_undo_object_allocator( a ),
        _shared_undo_id_allocator( a ),
        _indices( a ),
        _by_id( typename id_table_type::allocator_type( get_allocator_helper_t<value_type>::get_generic_allocator(a) ) ),
        _size_of_value_type( sizeof(value_type) ),
        _size_of_this(sizeof(*this)) {}

      size_t get_item_additional_allocation() const {
        return _item_additional_allocation;
      }

      void recalculate_additional_allocation() {
        helpers::index_statistic_provider provider;
        helpers::index_statistic_info stats = provider.gather_statistics(_indices, /* onlyStaticInfo */ false);
        _item_additional_allocation = stats._item_additional_allocation;
      }

      /**
        * Construct a new element in the multi_index_container.
        * Set the ID to the next available ID, then increment _next_id and fire off on_create().
        */
      template<typename ...Args>
      const value_type& emplace( Args&&... args ) {
        auto new_id = _next_id;
        auto a = _indices.get_allocator();
        auto insert_result = _indices.emplace( get_allocator_helper_t<value_type>::get_generic_allocator(a), new_id, std::forward<Args>( args )... );

        if( !insert_result.second ) {
          CHAINBASE_THROW_EXCEPTION(std::logic_error(
            "could not insert object, most likely a uniqueness constraint was violated inside index holding types: " + get_type_name()));
        }

        insert_by_id( insert_result.first );
        ++_next_id;
        on_create( *insert_result.first );
        if constexpr( value_type::has_dynamic_alloc_t::value )
          _item_additional_allocation += insert_result.first->get_dynamic_alloc();
        return *insert_result.first;
      }

      /**
        * Construct a new element and puts in the multi_index_container, basing on snapshot stream.
        */
      void unpack_from_snapshot(typename value_type::id_type objectId, std::function<void(value_type&)>&& unpack,
        std::function<std::string(const fc::variant&)>&& preetify) {
        _next_id = objectId;
        auto a = _indices.get_allocator();
        value_type tmp(get_allocator_helper_t<value_type>::get_generic_allocator(a), objectId, std::move(unpack));

        auto insert_result = _indices.emplace(std::move(tmp));

        if(!insert_result.second) {
          std::string s = preetify(fc::variant(tmp));

          const auto& conflictingObject = *insert_result.first;
          std::string s2 = preetify(fc::variant(conflictingObject));
          std::string msg = "could not insert unpacked object, most likely a uniqueness constraint was violated: `" + s +
            std::string("' conflicting object:`") + s2 + "'";

          CHAINBASE_THROW_EXCEPTION(std::logic_error(msg));
          }

        insert_by_id( insert_result.first );
        ++_next_id;

        on_create(*insert_result.first);
        // no need to correct _item_additional_allocation here - whole value is recalculated at the end of load
      }

      template<typename Modifier>
      void modify( const value_type& obj, Modifier&& m ) {
        on_modify( obj );
        const id_type id = obj.get_id();

        fc::exception_ptr fc_exception_ptr;
        std::exception_ptr std_exception_ptr;

        auto safe_modifier = [&m, &fc_exception_ptr, &std_exception_ptr](value_type& obj) {
          try
          {
            m(obj);
          }
          catch(const fc::exception& e)
          {
            fc_exception_ptr = e.dynamic_copy_exception();
          }
          catch(...)
          {
            std_exception_ptr = std::current_exception();
          }
        };

        auto itr = _indices.iterator_to( obj );

        size_t old_size = 0, new_size = 0;
        if constexpr( value_type::has_dynamic_alloc_t::value )
          old_size = obj.get_dynamic_alloc();
        bool ok = true;
        if constexpr( key_snapshot::supported )
        {
          // Boost re-indexes by checking every index for the element's position (neighbours in each ordered
          // index, the bucket in each hashed one) - when no key changed, all those checks would succeed and
          // leave the element in place, so they are skipped; otherwise Boost re-indexes the updated element
          const auto old_keys = key_snapshot::take( _indices, obj );
          safe_modifier( const_cast< value_type& >( obj ) );
          if constexpr( value_type::has_dynamic_alloc_t::value )
            new_size = obj.get_dynamic_alloc();
          if( !( key_snapshot::take( _indices, obj ) == old_keys ) )
            ok = _indices.modify( itr, []( value_type& ) {} );
        }
        else
        {
          ok = _indices.modify( itr, safe_modifier );
          if constexpr( value_type::has_dynamic_alloc_t::value )
            new_size = obj.get_dynamic_alloc();
        }

        // Boost erases an element it cannot re-index
        if( !ok )
          _by_id.erase( id );

        if(fc_exception_ptr)
          fc_exception_ptr->dynamic_rethrow_exception();
        else if(std_exception_ptr)
          std::rethrow_exception(std_exception_ptr);

        if(!ok)
        {
          CHAINBASE_THROW_EXCEPTION(std::logic_error(
            "Could not modify object, most likely a uniqueness constraint was violated inside index holding types: " + get_type_name()));
        }

        if constexpr( value_type::has_dynamic_alloc_t::value )
          _item_additional_allocation += new_size - old_size;
      }

      void remove( const value_type& obj )
      {
        if constexpr( needs_remove_check<value_type>::value )
          obj.check_on_remove();
        size_t size = 0;
        if constexpr( value_type::has_dynamic_alloc_t::value )
          size = obj.get_dynamic_alloc();
        on_remove( obj );
        _by_id.erase( obj.get_id() );
        _indices.erase( _indices.iterator_to( obj ) );
        if constexpr( value_type::has_dynamic_alloc_t::value )
          _item_additional_allocation -= size;
      }

      template< typename ByIndex >
      typename MultiIndexType::template index_iterator<ByIndex>::type erase(typename MultiIndexType::template index_iterator<ByIndex>::type objI)
      {
        if constexpr( needs_remove_check<value_type>::value )
          objI->check_on_remove();
        auto& idx = _indices.template get< ByIndex >();
        size_t size = 0;
        if constexpr( value_type::has_dynamic_alloc_t::value )
          size = objI->get_dynamic_alloc();
        on_remove( *objI );
        _by_id.erase( objI->get_id() );
        const auto ret = idx.erase(objI);
        if constexpr( value_type::has_dynamic_alloc_t::value )
          _item_additional_allocation -= size;
        return ret;
      }

      template< typename U = value_type, typename std::enable_if_t< U::enable_no_undo_t::value, bool > = true >
      void remove_no_undo( const U& obj )
      {
        // if you have doubts that you can use this routine, most likely you must not use it;
        // if you don't have doubts about it, you most likely should have them :o)
        size_t size = 0;
        if constexpr( value_type::has_dynamic_alloc_t::value )
          size = obj.get_dynamic_alloc();
        _by_id.erase( obj.get_id() );
        _indices.erase( _indices.iterator_to( obj ) );
        if constexpr( value_type::has_dynamic_alloc_t::value )
          _item_additional_allocation -= size;
      }

      template< typename ByIndex, typename ExternalStorageProcessor, typename Iterator = typename MultiIndexType::template index_iterator<ByIndex>::type >
      void move_to_external_storage(Iterator begin, Iterator end, ExternalStorageProcessor&& processor)
      {
        auto& idx = _indices.template get< ByIndex >();

        for(auto objectI = begin; objectI != end;)
        {
          bool allow_removal = processor(*objectI);

          auto nextI = objectI;
          ++nextI;
          if(allow_removal)
          {
            size_t size = 0;
            if constexpr( value_type::has_dynamic_alloc_t::value )
              size = objectI->get_dynamic_alloc();
            _by_id.erase( objectI->get_id() );
            auto successor = idx.erase(objectI);
            FC_ASSERT(successor == nextI);
            if constexpr( value_type::has_dynamic_alloc_t::value )
              _item_additional_allocation -= size;
            objectI = successor;
          }
          else
          {
            /// Move to the next object
            objectI = nextI;
          }
        }
      }

      /// The object with the given id, found in constant time, or nullptr when there is none.
      const value_type* find_by_id( id_type id )const
      {
        return _by_id.find( id );
      }

      /// Every object of the index in id order, whether or not the container has an ordered by_id index.
      const id_table_type& objects_by_id()const
      {
        return _by_id;
      }

      size_t get_id_table_allocation()const
      {
        return _by_id.allocated_memory();
      }

      template<typename CompatibleKey>
      const value_type* find( CompatibleKey&& key )const {
        if constexpr( std::is_convertible_v< std::decay_t< CompatibleKey >, id_type > )
          return find_by_id( key );
        else
        {
          auto itr = _indices.find( std::forward<CompatibleKey>( key ) );
          if( itr != _indices.end() ) return &*itr;
          return nullptr;
        }
      }

      template<typename CompatibleKey>
      const value_type& get( CompatibleKey&& key )const {
        auto ptr = find( std::forward<CompatibleKey>( key ) );
        if( !ptr ) CHAINBASE_THROW_EXCEPTION( std::out_of_range("key not found") );
        return *ptr;
      }

      /// Changes that add or remove elements must go through generic_index, which keeps the id table up to date.
      index_type& mutable_indices() { return _indices; }

      const index_type& indices()const { return _indices; }

      void clear()
      {
        _by_id.clear();
        _indices.clear();
        _item_additional_allocation = 0;
      }

      // TODO: This function needs some work to make it consistent on failure.
      void start_undo_session()
      {
        ++_revision;

        _stack.emplace_back( *this );
        _stack.back().old_next_id = _next_id;
        _stack.back().revision = _revision;
      }

      const index_type& indicies()const { return _indices; }
      int64_t revision()const { return _revision; }

      id_type get_next_id() const
      {
        return _next_id;
      }

      void store_next_id(id_type next_id)
      {
        _next_id = next_id;
      }

      /**
        *  Restores the state to how it was prior to the current session discarding all changes
        *  made between the last revision and the current revision.
        */
      void undo( bool keep_alive = false )
      {
        if( !enabled() ) return;

        auto& head = _stack.back();

        for( auto& item : head.old_values )
        {
          bool ok = false;
          size_t old_size = 0;
          size_t new_size = 0;
          const value_type* current = _by_id.find( item.second.get_id() );
          if( current != nullptr )
          {
            auto itr = _indices.iterator_to( *current );
            const id_type id = current->get_id();
            if constexpr( value_type::has_dynamic_alloc_t::value )
            {
              old_size = itr->get_dynamic_alloc();
              new_size = item.second.get_dynamic_alloc();
            }
            ok = _indices.modify( itr, [&]( value_type& v )
            {
              v = std::move( item.second );
            } );
            if( !ok )
              _by_id.erase( id );
          }
          else
          {
            if constexpr( value_type::has_dynamic_alloc_t::value )
              new_size = item.second.get_dynamic_alloc();
            auto insert_result = _indices.emplace( std::move( item.second ) );
            ok = insert_result.second;
            if( ok )
              insert_by_id( insert_result.first );
          }

          if( !ok )
          {
            CHAINBASE_THROW_EXCEPTION(std::logic_error(
              "Could not modify object, most likely a uniqueness constraint was violated inside index holding types: "
                + get_type_name()));
          }
          if constexpr( value_type::has_dynamic_alloc_t::value )
            _item_additional_allocation += new_size - old_size;
        }

        for( const auto& id : head.new_ids )
        {
          const value_type* object = _by_id.find( id );

          if(object == nullptr)
          {
            CHAINBASE_THROW_EXCEPTION(std::logic_error("unable to find object with id: " +
              std::to_string(id) + "in the index holding types: " + get_type_name()));
          }

          size_t size = 0;
          if constexpr( value_type::has_dynamic_alloc_t::value )
            size = object->get_dynamic_alloc();
          _by_id.erase( id );
          _indices.erase( _indices.iterator_to( *object ) );
          if constexpr( value_type::has_dynamic_alloc_t::value )
            _item_additional_allocation -= size;
        }
        _next_id = head.old_next_id;

        for( auto& item : head.removed_values )
        {
          size_t new_size = 0;
          if constexpr( value_type::has_dynamic_alloc_t::value )
            new_size = item.second.get_dynamic_alloc();
          auto insert_result = _indices.emplace( std::move( item.second ) );
          bool ok = insert_result.second;
          if( ok )
            insert_by_id( insert_result.first );
          if( !ok )
          {
            CHAINBASE_THROW_EXCEPTION(std::logic_error(
              "Could not restore object, most likely a uniqueness constraint was violated inside index holding types: " + get_type_name()));
          }
          if constexpr( value_type::has_dynamic_alloc_t::value )
            _item_additional_allocation += new_size;
        }

        if( keep_alive )
        {
          head.old_values.clear();
          head.new_ids.clear();
          head.removed_values.clear();
          //head.old_next_id stays the same
          //head.revision and _revision stay the same
        }
        else
        {
          _stack.pop_back();
          --_revision;
        }
      }

      /// True when undo() would change contents of the index.
      bool has_undo_changes()const
      {
        if( !enabled() ) return false;
        const auto& head = _stack.back();
        return !head.old_values.empty() || !head.removed_values.empty() || !head.new_ids.empty();
      }

      /**
        *  This method works similar to git squash, it merges the change set from the two most
        *  recent revision numbers into one revision number (reducing the head revision number)
        *
        *  This method does not change the state of the index, only the state of the undo buffer.
        */
      void squash( bool keep_alive = false )
      {
        if( !enabled() ) return;
        if( _stack.size() == 1 )
        {
          // squashing the only revision into empty stack effectively acts as commit
          if( keep_alive )
          {
            auto& head = _stack.back();
            head.old_values.clear();
            head.new_ids.clear();
            head.removed_values.clear();
            head.old_next_id = _next_id;
            ++_revision;
            head.revision = _revision;
          }
          else
          {
            _stack.pop_front();
          }
          return;
        }

        auto& state = _stack.back();
        auto& prev_state = _stack[_stack.size()-2];

        // An object's relationship to a state can be:
        // in new_ids            : new
        // in old_values (was=X) : upd(was=X)
        // in removed (was=X)    : del(was=X)
        // not in any of above   : nop
        //
        // When merging A=prev_state and B=state we have a 4x4 matrix of all possibilities:
        //
        //                   |--------------------- B ----------------------|
        //
        //                +------------+------------+------------+------------+
        //                | new        | upd(was=Y) | del(was=Y) | nop        |
        //   +------------+------------+------------+------------+------------+
        // / | new        | N/A        | new       A| nop       C| new       A|
        // | +------------+------------+------------+------------+------------+
        // | | upd(was=X) | N/A        | upd(was=X)A| del(was=X)C| upd(was=X)A|
        // A +------------+------------+------------+------------+------------+
        // | | del(was=X) | N/A        | N/A        | N/A        | del(was=X)A|
        // | +------------+------------+------------+------------+------------+
        // \ | nop        | new       B| upd(was=Y)B| del(was=Y)B| nop      AB|
        //   +------------+------------+------------+------------+------------+
        //
        // Each entry was composed by labelling what should occur in the given case.
        //
        // Type A means the composition of states contains the same entry as the first of the two merged states for that object.
        // Type B means the composition of states contains the same entry as the second of the two merged states for that object.
        // Type C means the composition of states contains an entry different from either of the merged states for that object.
        // Type N/A means the composition of states violates causal timing.
        // Type AB means both type A and type B simultaneously.
        //
        // The merge() operation is defined as modifying prev_state in-place to be the state object which represents the composition of
        // state A and B.
        //
        // Type A (and AB) can be implemented as a no-op; prev_state already contains the correct value for the merged state.
        // Type B (and AB) can be implemented by copying from state to prev_state.
        // Type C needs special case-by-case logic.
        // Type N/A can be ignored or assert(false) as it can only occur if prev_state and state have illegal values
        // (a serious logic error which should never happen).
        //

        // We can only be outside type A/AB (the nop path) if B is not nop, so it suffices to iterate through B's three containers.

        for( auto& item : state.old_values )
        {
          if( prev_state.new_ids.find( item.second.get_id() ) != prev_state.new_ids.end() )
          {
            // new+upd -> new, type A
            continue;
          }
          if( prev_state.old_values.find( item.second.get_id() ) != prev_state.old_values.end() )
          {
            // upd(was=X) + upd(was=Y) -> upd(was=X), type A
            continue;
          }
          // del+upd -> N/A
          assert( prev_state.removed_values.find( item.second.get_id() ) == prev_state.removed_values.end() );
          // nop+upd(was=Y) -> upd(was=Y), type B
          prev_state.old_values.emplace( std::move(item) );
        }

        // *+new, but we assume the N/A cases don't happen, leaving type B nop+new -> new
        for( const auto& id : state.new_ids )
          prev_state.new_ids.insert(id);

        // *+del
        for( auto& obj : state.removed_values )
        {
          if( prev_state.new_ids.find( obj.second.get_id() ) != prev_state.new_ids.end() )
          {
            // new + del -> nop (type C)
            prev_state.new_ids.erase( obj.second.get_id() );
            continue;
          }
          auto it = prev_state.old_values.find( obj.second.get_id() );
          if( it != prev_state.old_values.end() )
          {
            // upd(was=X) + del(was=Y) -> del(was=X)
            prev_state.removed_values.emplace( std::move(*it) );
            prev_state.old_values.erase( obj.second.get_id() );
            continue;
          }
          // del + del -> N/A
          assert( prev_state.removed_values.find( obj.second.get_id() ) == prev_state.removed_values.end() );
          // nop + del(was=Y) -> del(was=Y)
          prev_state.removed_values.emplace( std::move(obj) ); //[obj.second->get_id()] = std::move(obj.second);
        }

        if( keep_alive )
        {
          state.old_values.clear();
          state.new_ids.clear();
          state.removed_values.clear();
          state.old_next_id = _next_id;
          //head.revision and _revision stay the same
        }
        else
        {
          _stack.pop_back();
          --_revision;
        }
      }

      /**
        * Discards all undo history prior to revision
        */
      void commit( int64_t revision )
      {
        while( _stack.size() && _stack[0].revision <= revision )
        {
          _stack.pop_front();
        }
      }

      /**
        * Unwinds all undo states
        */
      void undo_all()
      {
        while( enabled() )
          undo();
      }

      void set_revision( int64_t revision )
      {
        if( _stack.size() != 0 ) CHAINBASE_THROW_EXCEPTION( std::logic_error("cannot set revision while there is an existing undo stack") );
        _revision = revision;
      }

      /// whether find_at_revision() can tell the objects as they were at @p revision: the undo states reach back to it
      bool reaches_back_to( int64_t revision )const
      {
        const int64_t oldest = _stack.empty() ? _revision : _stack.front().revision - 1;
        return oldest <= revision && revision <= _revision;
      }

      /**
        * The object @p id as it was at @p revision, which reaches_back_to(): as the undo state of the first later revision
        * that changed or removed it keeps it, else as it is; nullptr if it didn't exist then. Valid until the undo states
        * or the object change
        */
      const value_type* find_at_revision( const id_type& id, int64_t revision )const
      {
        for( const auto& state : _stack )
        {
          if( state.revision <= revision )
            continue;
          if( state.new_ids.count( id ) )
            return nullptr;
          auto itr = state.old_values.find( id );
          if( itr != state.old_values.end() )
            return &itr->second;
          itr = state.removed_values.find( id );
          if( itr != state.removed_values.end() )
            return &itr->second;
        }
        auto itr = _indices.find( id );
        return itr == _indices.end() ? nullptr : &*itr;
      }

      /**
        * An object that existed at @p revision, which reaches_back_to(), was removed since, and @p matches: as the undo
        * state that removed it keeps it; nullptr if there is none. Walks every object the undo states after @p revision
        * removed. Valid until the undo states change
        */
      template< typename Predicate >
      const value_type* find_removed_since_revision( int64_t revision, Predicate&& matches )const
      {
        for( const auto& state : _stack )
        {
          if( state.revision <= revision )
            continue;
          for( const auto& [ id, value ] : state.removed_values )
            if( matches( value ) && find_at_revision( id, revision ) != nullptr )
              return &value;
        }
        return nullptr;
      }

      /**
        * Calls @p visit with each object the undo state of @p revision removed, as that state keeps it; with none if no
        * undo state has that revision. Valid until the undo states change
        */
      template< typename Visitor >
      void for_each_removed_at_revision( int64_t revision, Visitor&& visit )const
      {
        const auto state = std::lower_bound( _stack.begin(), _stack.end(), revision,
          []( const undo_state& s, int64_t r ) { return s.revision < r; } );
        if( state == _stack.end() || state->revision != revision )
          return;
        for( const auto& [ id, value ] : state->removed_values )
          visit( value );
      }

#ifdef IS_TEST_NET
      // for debug purposes only
      size_t get_undo_depth() const { return _stack.size(); }
#endif
    private:
      bool enabled()const { return _stack.size(); }

      /// Records the element just added to _indices in the id table, taking it out of _indices again when the table
      /// cannot grow, so that both always hold the same elements.
      void insert_by_id( typename index_type::iterator element )
      {
        try
        {
          _by_id.insert( element->get_id(), *element );
        }
        catch( ... )
        {
          _indices.erase( element );
          throw;
        }
      }

      void on_modify( const value_type& v )
      {
        if( !enabled() ) return;

        auto& head = _stack.back();

        if( head.new_ids.find( v.get_id() ) != head.new_ids.end() )
          return;

        auto itr = head.old_values.find( v.get_id() );
        if( itr != head.old_values.end() )
          return;

        head.old_values.emplace( v.get_id(), v.copy_chain_object() );
      }

      void on_remove( const value_type& v )
      {
        if( !enabled() ) return;

        auto& head = _stack.back();
        if( head.new_ids.count( v.get_id() ) )
        {
          head.new_ids.erase( v.get_id() );
          return;
        }

        auto itr = head.old_values.find( v.get_id() );
        if( itr != head.old_values.end() )
        {
          head.removed_values.emplace( std::move( *itr ) );
          head.old_values.erase( v.get_id() );
          return;
        }

        if( head.removed_values.count( v.get_id() ) )
          return;

        head.removed_values.emplace( v.get_id(), v.copy_chain_object() );
      }

      void on_create( const value_type& v )
      {
        if( !enabled() ) return;
        auto& head = _stack.back();

        head.new_ids.insert( v.get_id() );
      }

      t_deque< undo_state > _stack;
      // Shared allocators used as 'impl' in all undo_state layers
      undo_state_allocator<typename undo_state::id_value_type_map::stored_allocator_type::value_type> _shared_undo_object_allocator;
      undo_state_allocator<typename undo_state::id_type_set::stored_allocator_type::value_type> _shared_undo_id_allocator;

      /**
        *  Each new session increments the revision, a squash will decrement the revision by combining
        *  the two most recent revisions into one revision.
        *
        *  Commit will discard all revisions prior to the committed revision.
        */
      int64_t                         _revision = 0;
      size_t                          _item_additional_allocation = 0;
      id_type                         _next_id = id_type(0);
      index_type                      _indices;
      /// Every element of _indices by its id, updated wherever an element is added to or erased from _indices.
      id_table_type                   _by_id;
      uint32_t                        _size_of_value_type = 0;
      uint32_t                        _size_of_this = 0;
  };

  template<typename BaseIndex>
  class index final : public abstract_index
  {
    public:
      using abstract_index::statistic_info;

      index( BaseIndex& base ):abstract_index( &base ),_base(base){}

      virtual void     start_undo_session() override { _base.start_undo_session(); }
      virtual void     set_revision( int64_t revision ) override { _base.set_revision( revision ); }
      virtual int64_t  revision() const override { return _base.revision(); }
      virtual void     undo( bool keep_alive = false ) const override
      {
        if( _base.has_undo_changes() )
          ++_undo_change_count;
        _base.undo( keep_alive );
      }
      virtual void     squash( bool keep_alive = false ) const override { _base.squash( keep_alive ); }
      virtual void     commit( int64_t revision ) const override { _base.commit(revision); }
      virtual void     undo_all() const override { ++_undo_change_count; _base.undo_all(); }
      virtual uint32_t type_id() const override { return BaseIndex::value_type::type_id; }

      virtual statistic_info get_statistics() const override
      {
        helpers::index_statistic_provider provider;
        /* For testing:
        helpers::index_statistic_info stats = provider.gather_statistics(_base.indices(), false); //static and additional
        FC_ASSERT( stats._item_additional_allocation == _base.get_item_additional_allocation(),
          "Wrong value calculated for additional item allocation (${c} vs actual ${a})",
          ( "c", _base.get_item_additional_allocation() )( "a", stats._item_additional_allocation ) );
        /*/
        helpers::index_statistic_info stats = provider.gather_statistics(_base.indices(), true); //only static
        stats._item_additional_allocation = _base.get_item_additional_allocation();
        //*/
        stats._additional_container_allocation += _base.get_id_table_allocation();
        return stats;
      }

      virtual size_t size() const override
      {
        return _base.indicies().size();
      }

      virtual void clear() override
      {
        _base.clear();
      }

      virtual void dump_snapshot(snapshot_writer& writer) const override
      {
        generic_index_snapshot_dumper<BaseIndex> dumper(_base, writer);
        dumper.dump(_base.get_next_id());
      }

      virtual void load_snapshot(snapshot_reader& reader) override
      {
        clear();
        generic_index_snapshot_loader<BaseIndex> loader(_base, reader);
        auto next_id = loader.load();
        _base.store_next_id(next_id);
        _base.recalculate_additional_allocation();
      }

    private:
      BaseIndex& _base;
  };

  struct lock_exception : public std::exception
  {
    explicit lock_exception() {}
    virtual ~lock_exception() {}

    virtual const char* what() const noexcept { return "Unable to acquire database lock"; }
  };

  /// Thrown when some of the indexes the running build adds are stored in `shared_memory_file` and others are not, as
  /// a first open interrupted before it constructed every index, or a build that adds other indexes, leaves the state.
  class index_set_mismatch : public std::logic_error
  {
    public:
      using std::logic_error::logic_error;
  };

  /// Thrown when `shared_memory_file` holds a state whose creation did not complete, or whose segment lock is held by a
  /// process that was killed while it held it: a replay (or a snapshot load) is needed.
  class incomplete_state : public std::logic_error
  {
    public:
      using std::logic_error::logic_error;
  };

  /**
    *  This class
    */
  class database
  {
    private:
      class abstract_index_type
      {
        public:
          abstract_index_type() {}
          virtual ~abstract_index_type() {}

          virtual void add_index( database& db ) = 0;
      };

      template< typename IndexType >
      class index_type_impl : public abstract_index_type
      {
        virtual void add_index( database& db ) override
        {
          db.add_index_helper< IndexType >();
        }
      };

      void wipe_indexes();

    public:
      enum open_flags : uint32_t
      {
        /// Opens an existing storage without writing to its files. The file is locked for reading before it is mapped,
        /// so a storage in use by another process is refused at once, and the mapping is private and read-only except
        /// for the segment manager's header, so it does not commit memory for the whole file. Indexes missing from
        /// the storage cannot be created.
        read_only_storage = 1,
        /// Marks a storage this open creates as being created until complete_creation() is called. An open of a
        /// storage still marked so is refused with incomplete_state, whether or not it passes this flag.
        track_creation = 2
      };

      virtual ~database() = default;

      void open( const bfs::path& dir, uint32_t flags = 0, size_t shared_file_size = 0, const boost::any& database_cfg = nullptr, const helpers::environment_extension_resources* environment_extension = nullptr );
      void close();
      void flush();
      /// Removes the mark track_creation put on the storage when this open created it; does nothing otherwise.
      void complete_creation();

    protected:
      void wipe( const bfs::path& dir );

    public:
      /// Grows the storage and maps it again. The old mapping is gone before the new one is made, so a failure to
      /// map the storage again aborts the process after logging its cause: nothing could run on the storage any more.
      void resize( size_t new_shared_file_size );
      void set_require_locking( bool enable_require_locking );

      /// Publishes a newly created state file under its final name as link() does, returning 0 or an errno value.
      /// Replaceable so that tests can simulate a filesystem without hard links.
      using link_file_function = std::function< int( const bfs::path& existing, const bfs::path& new_name ) >;
      void set_link_file_function( link_file_function link_file ) { _link_file = std::move( link_file ); }

      /// Drops the pages of a state file from the page cache before open maps it for writing, as
      /// posix_fadvise( POSIX_FADV_DONTNEED ) does. Replaceable so that tests can observe when it happens.
      using evict_page_cache_function = std::function< void( const bfs::path& state_file ) >;
      void set_evict_page_cache_function( evict_page_cache_function evict_page_cache ) { _evict_page_cache = std::move( evict_page_cache ); }

      /// Requests huge pages for the mapping of the state file at address, after every open and resize maps it for
      /// writing, as advise_huge_pages does, returning 0 or an errno value. Replaceable so that tests can observe it and
      /// simulate a failure.
      using advise_huge_pages_function = std::function< int( void* address, size_t size ) >;
      void set_advise_huge_pages_function( advise_huge_pages_function advise ) { _advise_huge_pages = std::move( advise ); }

#ifdef CHAINBASE_CHECK_LOCKING
      void require_lock_fail( const char* method, const char* lock_type, const char* tname )const;

      void require_read_lock( const char* method, const char* tname )const
      {
        if( BOOST_UNLIKELY( _enable_require_locking && (_read_lock_count <= 0) ) )
          require_lock_fail(method, "read", tname);
      }

      void require_write_lock( const char* method, const char* tname )
      {
        if( BOOST_UNLIKELY( _enable_require_locking && (_write_lock_count <= 0) ) )
          require_lock_fail(method, "write", tname);
      }
#endif

      struct undo_session_guard
      {
      public:
        undo_session_guard( undo_session_guard&& guard )
          : _db( guard._db ), _undo_on_destroy( guard._undo_on_destroy )
        {
          guard._undo_on_destroy = false;
        }
        undo_session_guard( const undo_session_guard& guard ) = delete;
        // move/copy operators not possible due to reference

        ~undo_session_guard()
        {
          if( _undo_on_destroy )
            undo();
        }

        void push()
        {
          _undo_on_destroy = false;
        }

        void squash( bool keep_alive = false )
        {
          _db.squash( keep_alive );
          if( !keep_alive )
            _undo_on_destroy = false;
        }

        void undo( bool keep_alive = false )
        {
          _db.undo( keep_alive );
          if( !keep_alive )
            _undo_on_destroy = false;
        }

      private:
        friend class database;

        undo_session_guard( database& db )
          : _db( db ), _undo_on_destroy( not db._index_list.empty() )
        {}

        database& _db;
        bool _undo_on_destroy = false;
      };

      undo_session_guard start_undo_session();

      int64_t revision()const
      {
        if( _index_list.empty() )
          return -1;
        return _index_list[0]->revision();
      }

      void undo( bool keep_alive = false );
      void squash( bool keep_alive = false );
      void commit( int64_t revision );
      void undo_all();


      void set_revision( int64_t revision )
      {
        CHAINBASE_REQUIRE_WRITE_LOCK( "set_revision", int64_t );
        for( const auto& i : _index_list )
          i->set_revision( revision );
      }

      template<typename MultiIndexType>
      void add_index()
      {
        auto new_index = unique_ptr< abstract_index_type >( new index_type_impl< MultiIndexType >());
        new_index->add_index( *this );
        _index_types.push_back( std::move(new_index) );
      }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull"
      auto get_segment_manager() -> decltype( ((bip::managed_mapped_file*)nullptr)->get_segment_manager())
      {
        return _segment_manager;
      }
#pragma GCC diagnostic pop

      unsigned long long get_total_system_memory() const
      {
#if !defined( __APPLE__ ) // OS X does not support _SC_AVPHYS_PAGES
        long pages = sysconf(_SC_AVPHYS_PAGES);
        long page_size = sysconf(_SC_PAGE_SIZE);
        return pages * page_size;
#else
        return 0;
#endif
      }

      size_t get_free_memory()const
      {
        return _segment_manager->get_free_memory();
      }

      bool has_contiguous_free_memory( size_t size )const
      {
        return chainbase::has_contiguous_free_memory( _segment_manager, size );
      }

      size_t get_largest_free_block()const
      {
        return chainbase::get_largest_free_block( _segment_manager );
      }

      size_t get_max_memory()const
      {
        return _file_size;
      }

      // Template method declarations - implementations in chainbase.inl
      // has_index kept inline since it's called by inline get_index<MultiIndexType, ByIndex>
      template<typename MultiIndexType>
      bool has_index() const
      {
        CHAINBASE_REQUIRE_READ_LOCK("get_index", typename MultiIndexType::value_type);
        typedef generic_index<MultiIndexType> index_type;
        return _index_map.size() > index_type::value_type::type_id && _index_map[index_type::value_type::type_id];
      }

      template<typename MultiIndexType>
      const generic_index<MultiIndexType>& get_index() const;

      // Two-parameter version kept inline - too many ByIndex tag combinations to explicitly instantiate
      template<typename MultiIndexType, typename ByIndex>
      auto get_index() const -> decltype( ((generic_index<MultiIndexType>*)( nullptr ))->indicies().template get<ByIndex>() )
      {
        CHAINBASE_REQUIRE_READ_LOCK("get_index", typename MultiIndexType::value_type);
        typedef generic_index<MultiIndexType> index_type;
        typedef index_type*                   index_type_ptr;

        if( !has_index< MultiIndexType >() )
        {
          std::string type_name = boost::core::demangle( typeid( typename index_type::value_type ).name() );
          CHAINBASE_THROW_EXCEPTION( std::runtime_error( "unable to find index for " + type_name + " in database" ) );
        }

        return index_type_ptr( _index_map[index_type::value_type::type_id]->get() )->indicies().template get<ByIndex>();
      }

      template<typename MultiIndexType>
      generic_index<MultiIndexType>& get_mutable_index();

      /// See abstract_index::get_undo_change_count().
      template<typename MultiIndexType>
      uint64_t get_undo_change_count() const
      {
        typedef generic_index<MultiIndexType> index_type;
        if( !has_index< MultiIndexType >() )
        {
          std::string type_name = boost::core::demangle( typeid( typename index_type::value_type ).name() );
          CHAINBASE_THROW_EXCEPTION( std::runtime_error( "unable to find index for " + type_name + " in database" ) );
        }
        return _index_map[index_type::value_type::type_id]->get_undo_change_count();
      }

      template<typename MultiIndexType>
      void add_index_extension( std::shared_ptr< index_extension > ext )
      {
        typedef generic_index<MultiIndexType> index_type;

        if( !has_index< MultiIndexType >() )
        {
          std::string type_name = boost::core::demangle( typeid( typename index_type::value_type ).name() );
          CHAINBASE_THROW_EXCEPTION( std::runtime_error( "unable to find index for " + type_name + " in database" ) );
        }

        _index_map[index_type::value_type::type_id]->add_index_extension( ext );
      }

      template< typename ObjectType, typename IndexedByType, typename CompatibleKey >
      const ObjectType* find( CompatibleKey&& key )const
      {
        CHAINBASE_REQUIRE_READ_LOCK("find", ObjectType);
        typedef typename get_index_type< ObjectType >::type index_type;
        if constexpr( std::is_same_v< IndexedByType, by_id > &&
          std::is_convertible_v< std::decay_t< CompatibleKey >, typename generic_index< index_type >::id_type > )
          return get_index< index_type >().find_by_id( key );
        else
        {
          const auto& idx = get_index< index_type >().indicies().template get< IndexedByType >();
          auto itr = idx.find( std::forward< CompatibleKey >( key ) );
          if( itr == idx.end() ) return nullptr;
          return &*itr;
        }
      }

      template< typename ObjectType >
      const ObjectType* find( oid< ObjectType > key = oid_ref< ObjectType >() ) const
      {
        CHAINBASE_REQUIRE_READ_LOCK("find", ObjectType);
        typedef typename get_index_type< ObjectType >::type index_type;
        return get_index< index_type >().find_by_id( key );
      }

      template< typename ObjectType, typename IndexedByType, typename CompatibleKey >
      const ObjectType& get( CompatibleKey&& key )const
      {
        CHAINBASE_REQUIRE_READ_LOCK("get", ObjectType);
        auto obj = find< ObjectType, IndexedByType >( std::forward< CompatibleKey >( key ) );
        if( !obj )
        {
          typedef typename get_index_type< ObjectType >::type index_type;
          std::string index_type_name = boost::core::demangle(typeid(typename index_type::value_type).name());
          std::string indexed_by_typename = boost::core::demangle(typeid(IndexedByType).name());
          std::string compatible_key_typename = boost::core::demangle(typeid(CompatibleKey).name());
            
          fc::exception msg_format_helper(FC_LOG_MESSAGE(error, "unknown key: ${key} of type: ${kt} at multiindex lookup: ${multiindex}.index<${indexed_by_typename}>",
            ("kt", compatible_key_typename)("multiindex", index_type_name)("indexed_by_typename", indexed_by_typename)("key", key)));

          CHAINBASE_THROW_EXCEPTION(std::out_of_range(msg_format_helper.to_detail_string() ));
        }
        return *obj;
      }

      template< typename ObjectType >
      const ObjectType& get( const oid< ObjectType >& key = oid_ref< ObjectType >() )const
      {
        CHAINBASE_REQUIRE_READ_LOCK("get", ObjectType);
        auto obj = find< ObjectType >( key );
        if( !obj )
        {
          typedef typename get_index_type< ObjectType >::type index_type;
          std::string compatible_key_typename = boost::core::demangle(typeid(ObjectType).name());

          std::string index_type_name = boost::core::demangle(typeid(typename index_type::value_type).name());

          fc::exception msg_format_helper(FC_LOG_MESSAGE(error, "unknown key: ${key} of type: oid<${kt}> at multiindex lookup: ${multiindex}",
            ("kt", compatible_key_typename)("multiindex", index_type_name)("key", key)));

          CHAINBASE_THROW_EXCEPTION(std::out_of_range(msg_format_helper.to_detail_string()));
        }
        return *obj;
      }

      template<typename ObjectType, typename Modifier>
      void modify( const ObjectType& obj, Modifier&& m )
      {
        CHAINBASE_REQUIRE_WRITE_LOCK("modify", ObjectType);
        typedef typename get_index_type<ObjectType>::type index_type;
        get_mutable_index<index_type>().modify( obj, std::forward<Modifier>( m ) );
      }

      template<typename ObjectType>
      void remove( const ObjectType& obj )
      {
        CHAINBASE_REQUIRE_WRITE_LOCK("remove", ObjectType);
        typedef typename get_index_type<ObjectType>::type index_type;
        return get_mutable_index<index_type>().remove( obj );
      }

      template<typename ObjectType>
      void remove_no_undo( const ObjectType& obj )
      {
        CHAINBASE_REQUIRE_WRITE_LOCK( "remove_no_undo", ObjectType );
        typedef typename get_index_type<ObjectType>::type index_type;
        return get_mutable_index<index_type>().remove_no_undo( obj );
      }

      template<typename ObjectType, typename ... Args>
      const ObjectType& create( Args&&... args )
      {
        CHAINBASE_REQUIRE_WRITE_LOCK("create", ObjectType);
        typedef typename get_index_type<ObjectType>::type index_type;
        return get_mutable_index<index_type>().emplace( std::forward<Args>( args )... );
      }

      template< typename ObjectType >
      size_t count()const
      {
        typedef typename get_index_type<ObjectType>::type index_type;
        return get_index< index_type >().indices().size();
      }

      template< typename Lambda >
      auto with_read_lock( Lambda&& callback, fc::microseconds wait_for_microseconds = fc::microseconds() ) -> decltype( (*(Lambda*)nullptr)() )
      {
        uint32_t lock_serial_number = _next_read_lock_serial_number.fetch_add(1, std::memory_order_relaxed);
        fc_dlog(fc::logger::get("chainlock"), "trying to get chainbase_read_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count} (#${lock_serial_number})", 
                ("_read_lock_count", _read_lock_count.load(std::memory_order_relaxed))
                ("_write_lock_count", _write_lock_count.load(std::memory_order_relaxed))
                (lock_serial_number));
        read_lock lock(_rw_lock, boost::defer_lock_t());

#ifdef CHAINBASE_CHECK_LOCKING
        BOOST_ATTRIBUTE_UNUSED
        int_incrementer ii(_read_lock_count, "read", lock_serial_number);
#endif

        if (wait_for_microseconds == fc::microseconds())
          lock.lock();
        else if (!lock.try_lock_for(boost::chrono::microseconds(wait_for_microseconds.count())))
        {
          fc_wlog(fc::logger::get("chainlock"),"timedout getting chainbase_read_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count} (#${lock_serial_number})",
                  ("_read_lock_count", _read_lock_count.load(std::memory_order_relaxed))
                  ("_write_lock_count", _write_lock_count.load(std::memory_order_relaxed))
                  (lock_serial_number));
          CHAINBASE_THROW_EXCEPTION( lock_exception() );
        }

        fc_dlog(fc::logger::get("chainlock"), "_read_lock_count=${_read_lock_count} (#${lock_serial_number})", 
                ("_read_lock_count", _read_lock_count.load(std::memory_order_relaxed))
                (lock_serial_number));

        return callback();
      }

      template< typename Lambda >
      auto with_write_lock( Lambda&& callback ) -> decltype( (*(Lambda*)nullptr)() )
      {
        uint32_t lock_serial_number = _next_write_lock_serial_number.fetch_add(1, std::memory_order_relaxed);
        fc_dlog(fc::logger::get("chainlock"), "trying to get chainbase_write_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count} (#${lock_serial_number})", 
                ("_read_lock_count", _read_lock_count.load(std::memory_order_relaxed))
                ("_write_lock_count", _write_lock_count.load(std::memory_order_relaxed))
                (lock_serial_number));
        write_lock lock(_rw_lock, boost::defer_lock_t());
#ifdef CHAINBASE_CHECK_LOCKING
        BOOST_ATTRIBUTE_UNUSED
        int_incrementer ii(_write_lock_count, "write", lock_serial_number);
#endif

        lock.lock();
        fc_dlog(fc::logger::get("chainlock"),"got chainbase_write_lock: read_lock_count=${_read_lock_count} write_lock_count=${_write_lock_count} (#${lock_serial_number})",
                ("_read_lock_count", _read_lock_count.load(std::memory_order_relaxed))
                ("_write_lock_count", _write_lock_count.load(std::memory_order_relaxed))
                (lock_serial_number));

        return callback();
      }

      template< typename IndexExtensionType, typename Lambda >
      void for_each_index_extension( Lambda&& callback )const
      {
        for( const abstract_index* idx : _index_list )
        {
          const index_extensions& exts = idx->get_index_extensions();
          for( const std::shared_ptr< index_extension >& e : exts )
          {
            std::shared_ptr< IndexExtensionType > e2 = std::dynamic_pointer_cast< IndexExtensionType >( e );
            if( e2 )
              callback( e2 );
          }
        }
      }

      typedef vector<abstract_index*> abstract_index_cntr_t;

      const abstract_index_cntr_t& get_abstract_index_cntr() const
        { return _index_list; }

      std::string get_decoded_state_objects_data_from_shm() const;
      void set_decoded_state_objects_data(const std::string& json);

      std::string get_blockchain_config_from_shm() const;
      void set_blockchain_config(const std::string& json);

      std::string get_plugins_from_shm() const;
      std::string get_environment_details() const;

    protected:
      bool get_is_open() const
        { return _is_open; }

      /// Called by resize once the storage is mapped again, possibly at another address: pointers and references
      /// into the segment held outside the index containers must be acquired again here.
      virtual void on_segment_remapped() {}

      /// Called by undo and undo_all before they change the state: an undone create erases its object and an undone
      /// remove recreates it at a new address, so pointers to objects held outside the index containers are stale.
      virtual void on_undo() {}

    private:
      template<typename MultiIndexType>
      void add_index_helper() {
        const uint16_t type_id = generic_index<MultiIndexType>::value_type::type_id;
        typedef generic_index<MultiIndexType>           index_type;
        typedef typename MultiIndexType::allocator_type index_alloc;

        std::string type_name = boost::core::demangle( typeid( typename index_type::value_type ).name() );

        if( !( _index_map.size() <= type_id || _index_map[ type_id ] == nullptr ) ) {
          CHAINBASE_THROW_EXCEPTION( std::logic_error( type_name + "::type_id is already in use" ) );
        }
        // the layout is checked first: a typed find of a container laid out differently asserts in debug builds
        const bool layout_is_recorded = verify_container_layout< index_type, typename index_type::id_table_type >( *_segment_manager, type_name );
        index_type* idx_ptr = layout_is_recorded ? _segment_manager->find< index_type >( type_name.c_str() ).first : nullptr;
        if( !idx_ptr )
        {
          if( _read_only_mapping )
            CHAINBASE_THROW_EXCEPTION( std::logic_error( "Index is not in the storage opened read-only: " + type_name ) );
          _at_least_one_index_is_created_now = true;
          if( _at_least_one_index_is_created_now && _at_least_one_index_was_created_earlier )
            CHAINBASE_THROW_EXCEPTION( index_set_mismatch( "The index " + type_name + " is not stored in `shared_memory_file`, but indexes added "
              "before it are: the first open of the state was interrupted, or a build that adds other indexes created it. A replay (or a snapshot load) is needed." ) );
          record_container_layout< index_type, typename index_type::id_table_type >( *_segment_manager, type_name );
          idx_ptr = _segment_manager->construct< index_type >( type_name.c_str() )( index_alloc( _segment_manager ) );
        }
        else
        {
          _at_least_one_index_was_created_earlier = true;
          if( _at_least_one_index_is_created_now && _at_least_one_index_was_created_earlier )
            CHAINBASE_THROW_EXCEPTION( index_set_mismatch( "The index " + type_name + " is stored in `shared_memory_file`, but indexes added "
              "before it are not: a build that adds other indexes created the state. A replay (or a snapshot load) is needed." ) );
        }

        if( type_id >= _index_map.size() )
          _index_map.resize( type_id + 1 );

        auto new_index = new index<index_type>( *idx_ptr );

        _index_map[ type_id ].reset( new_index );
        _index_list.push_back( new_index );
      }

      read_write_mutex                                            _rw_lock;

      class read_only_mapping;
      class state_file_lock;

      /// remapping: resize maps the file this process has just used again, so its pages are kept and it is not checked again.
      void open_storage( const bfs::path& dir, uint32_t flags, bool remapping, size_t shared_file_size, const boost::any& database_cfg, const helpers::environment_extension_resources* environment_extension );
      void request_huge_pages();

      unique_ptr<bip::managed_mapped_file>                        _segment;
      /// The storage opened with read_only_storage, in place of _segment.
      std::shared_ptr<read_only_mapping>                          _read_only_mapping;
      bip::managed_mapped_file::segment_manager*                  _segment_manager = nullptr;
      unique_ptr<bip::managed_mapped_file>                        _meta;
      /// Held from the first open of the storage for writing until it is closed, across resize.
      std::shared_ptr<state_file_lock>                            _state_file_lock;
      /// Empty for link() itself.
      link_file_function                                          _link_file;
      /// Empty for posix_fadvise() itself.
      evict_page_cache_function                                   _evict_page_cache;
      /// Empty for advise_huge_pages() itself.
      advise_huge_pages_function                                  _advise_huge_pages;

      /**
        * This is a sparse list of known indicies kept to accelerate creation of undo sessions
        */
      abstract_index_cntr_t                                       _index_list;

      /**
        * This is a full map (size 2^16) of all possible index designed for constant time lookup
        */
      vector<unique_ptr<abstract_index>>                          _index_map;

      vector<unique_ptr<abstract_index_type>>                     _index_types;

      bfs::path                                                   _data_dir;

      std::atomic<int32_t>                                        _read_lock_count = {0};
      std::atomic<int32_t>                                        _write_lock_count = {0};
      std::atomic<uint32_t>                                       _next_read_lock_serial_number = {0};
      std::atomic<uint32_t>                                       _next_write_lock_serial_number = {0};
      bool                                                        _enable_require_locking = false;

      bool                                                        _is_open = false;

      size_t                                                      _file_size = 0;
      boost::any                                                  _database_cfg = nullptr;

      bool                                                        _at_least_one_index_was_created_earlier = false;
      bool                                                        _at_least_one_index_is_created_now = false;
  };

} // namespace chainbase

