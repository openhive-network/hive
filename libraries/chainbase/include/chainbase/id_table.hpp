#pragma once

#include <chainbase/allocator_helpers.hpp>

#include <boost/interprocess/offset_ptr.hpp>

#include <cstddef>
#include <cstdint>
#include <new>

namespace chainbase {

  /**
    * Maps object ids to the objects stored in a generic_index, so that a lookup by id costs two loads instead of a walk
    * down the ordered by_id index.
    *
    * Ids are handed out in increasing order and objects are mostly removed in the order they were created, so the table
    * is split into pages of page_size consecutive ids: a page is allocated when the first object with an id in its range
    * is inserted and freed when the last one is erased. Memory follows the live objects (a slot of 8 bytes each, with
    * the rest of their pages) rather than the highest id ever issued, which only costs one page pointer per page_size ids.
    *
    * The table lives in the segment, next to the container it shortcuts, and only holds offset pointers, so it stays
    * valid when the segment is mapped again at another address.
    */
  template< typename T >
  class id_table
  {
    public:
      static constexpr uint32_t page_bits = 10;
      static constexpr size_t   page_size = size_t( 1 ) << page_bits;

    private:
      struct page
      {
        bip::offset_ptr< const T > slots[ page_size ];
        uint32_t                   live = 0;
      };
      using page_ptr = bip::offset_ptr< page >;

    public:
      using allocator_type = allocator< page_ptr >;

      explicit id_table( const allocator_type& a ) : _pages( a ) {}
      ~id_table() { clear(); }

      id_table( const id_table& ) = delete;
      id_table& operator=( const id_table& ) = delete;

      const T* find( size_t id )const
      {
        const size_t page_index = id >> page_bits;
        if( page_index >= _pages.size() )
          return nullptr;
        const page* p = _pages[ page_index ].get();
        if( p == nullptr )
          return nullptr;
        return p->slots[ id & ( page_size - 1 ) ].get();
      }

      /// Records object under id. The id must not be recorded already.
      void insert( size_t id, const T& object )
      {
        const size_t page_index = id >> page_bits;
        if( page_index >= _pages.size() )
          _pages.resize( page_index + 1 );
        page_ptr& p = _pages[ page_index ];
        if( p == nullptr )
        {
          page_allocator a( _pages.get_allocator() );
          p = a.allocate( 1 );
          new ( p.get() ) page();
        }
        p->slots[ id & ( page_size - 1 ) ] = &object;
        ++p->live;
      }

      /// Forgets the object recorded under id. The id must be recorded.
      void erase( size_t id )
      {
        page_ptr& p = _pages[ id >> page_bits ];
        p->slots[ id & ( page_size - 1 ) ] = nullptr;
        if( --p->live == 0 )
          free_page( p );
      }

      /// Bytes the table holds in the segment.
      size_t allocated_memory()const
      {
        size_t memory = _pages.capacity() * sizeof( page_ptr );
        for( const page_ptr& p : _pages )
        {
          if( p != nullptr )
            memory += sizeof( page );
        }
        return memory;
      }

      void clear()
      {
        for( page_ptr& p : _pages )
        {
          if( p != nullptr )
            free_page( p );
        }
        _pages.clear();
      }

    private:
      using page_allocator = allocator< page >;

      void free_page( page_ptr& p )
      {
        p->~page();
        page_allocator( _pages.get_allocator() ).deallocate( p, 1 );
        p = nullptr;
      }

      t_vector< page_ptr > _pages;
  };

} // namespace chainbase
