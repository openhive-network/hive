#pragma once

#include <graphene/net/config.hpp>
#include <graphene/net/core_messages.hpp>
#include <graphene/net/node.hpp>

#include <hive/chain/full_block.hpp>
#include <hive/chain/full_transaction.hpp>

#include <fc/exception/exception.hpp>

#include <boost/multi_index_container.hpp>
#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/tag.hpp>

#include <functional>
#include <memory>

namespace graphene { namespace net {

  // Cache of recently-seen messages, kept so we can serve peers' fetch requests without
  // hitting deeper storage.  NOTE: with the introduction of authoritative chain-state checks
  // (classify_advertised_block_id / has_item at delivery), this cache is no longer the
  // arbiter of "have we seen this block?" for block-id-capable peers -- it retains that duty
  // only for legacy message-hash advertisements, whose hashes cannot be checked against the
  // chain.  Its expiry semantics are a serving-window bound, not a correctness boundary.
  //
  // An item expires cache_duration_in_blocks applied blocks after it was cached, or, in a cache
  // given a lifetime, that long after it was cached however many blocks pass.  A cache given a
  // byte bound drops its oldest items first to stay within it, those cached as not advertised
  // (cache_unadvertised_message()) before any advertised one: peers ask for the items we advertised,
  // so items kept only to recognize them when advertised to us don't push those out.
  //
  // Lookups by message hash run on the p2p thread once per peer per relayed item, so that index
  // is hashed.  The contents-hash index stays ordered: it is off that path, and among items sharing
  // a contents hash (one transaction signed twice) its find() returns the first one cached.
  template <typename smart_ptr_type>
  class blockchain_tied_message_cache
  {
  private:
    static const uint32_t cache_duration_in_blocks = GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS;

    struct message_hash_index{};
    struct message_contents_hash_index{};
    struct block_clock_index{};
    struct time_index{};
    struct byte_bound_index{};

    struct message_info
    {
      smart_ptr_type item;
      uint32_t block_clock_when_received;
      fc::time_point time_when_received;
      /// what the item counts against the byte bound; 0 in a cache without one
      size_t bytes;
      /// false while it is cached by cache_unadvertised_message() only
      bool advertised;

      // for network performance stats
      message_propagation_data propagation_data;

      message_info(const smart_ptr_type& item,
                   uint32_t block_clock_when_received,
                   fc::time_point time_when_received,
                   size_t bytes,
                   bool advertised,
                   const message_propagation_data& propagation_data) :
        item(item),
        block_clock_when_received(block_clock_when_received),
        time_when_received(time_when_received),
        bytes(bytes),
        advertised(advertised),
        propagation_data(propagation_data)
      {}
    };
    static size_t get_item_size(const std::shared_ptr<full_block_type>& full_block)
    {
      return full_block->get_uncompressed_block_size();
    }
    static size_t get_item_size(const std::shared_ptr<full_transaction_type>& full_transaction)
    {
      return full_transaction->get_transaction_size();
    }
    struct get_message_contents_hash
    {
      typedef item_hash_t result_type;
      const item_hash_t& get_hash_from_item(const std::shared_ptr<full_block_type>& full_block) const
      {
        return full_block->get_block_id();
      }
      const item_hash_t& get_hash_from_item(const std::shared_ptr<full_transaction_type>& full_transaction) const
      {
        return full_transaction->get_transaction_id();
      }
      const item_hash_t& operator()(const message_info& info) const
      {
        return get_hash_from_item(info.item);
      }
    };
    struct get_message_hash
    {
      typedef item_hash_t result_type;
      const item_hash_t& get_message_hash_from_item(const std::shared_ptr<full_block_type>& full_block) const
      {
        return full_block->get_legacy_block_message_hash();
      }
      const item_hash_t& get_message_hash_from_item(const std::shared_ptr<full_transaction_type>& full_transaction) const
      {
        return full_transaction->get_legacy_transaction_message_hash();
      }
      const item_hash_t& operator()(const message_info& info) const
      {
        return get_message_hash_from_item(info.item);
      }
    };
    typedef boost::multi_index_container
      <message_info,
       boost::multi_index::indexed_by<
         boost::multi_index::hashed_unique<boost::multi_index::tag<message_hash_index>, get_message_hash, p2p_item_hash>,
         boost::multi_index::ordered_non_unique<boost::multi_index::tag<message_contents_hash_index>, get_message_contents_hash>,
         boost::multi_index::ordered_non_unique<boost::multi_index::tag<block_clock_index>,
                                                boost::multi_index::member<message_info, uint32_t, &message_info::block_clock_when_received>>,
         boost::multi_index::ordered_non_unique<boost::multi_index::tag<time_index>,
                                                boost::multi_index::member<message_info, fc::time_point, &message_info::time_when_received>>,
         boost::multi_index::ordered_non_unique<boost::multi_index::tag<byte_bound_index>,
                                                boost::multi_index::composite_key<message_info,
                                                  boost::multi_index::member<message_info, bool, &message_info::advertised>,
                                                  boost::multi_index::member<message_info, fc::time_point, &message_info::time_when_received>>>>> message_cache_container;

    message_cache_container _message_cache;
    uint32_t block_clock = 0;
    const fc::microseconds _lifetime;
    const size_t _max_bytes;
    size_t _bytes = 0;

    template <typename index_type, typename iterator_type>
    iterator_type erase_item(index_type& idx, iterator_type iter)
    {
      _bytes -= iter->bytes;
      return idx.erase(iter);
    }
    void expire(fc::time_point now);
    void keep_within_byte_bound();
    void insert(const smart_ptr_type& item, const message_propagation_data& propagation_data, fc::time_point now, bool advertised);

  public:
    /// Sizes the message hash index for @p expected_size items up front, so it does not rehash while the cache fills.
    /// With a nonzero @p lifetime, items expire that long after they were cached instead of by the block clock; with a
    /// nonzero @p max_bytes, the oldest items are dropped while the items held are larger than that in all, the ones
    /// not advertised first.
    explicit blockchain_tied_message_cache(size_t expected_size = 0, fc::microseconds lifetime = fc::microseconds(),
                                           size_t max_bytes = 0) :
      _lifetime(lifetime),
      _max_bytes(max_bytes)
    {
      _message_cache.template get<message_hash_index>().reserve(expected_size);
    }

    /// a block was applied: it extended our chain or made us switch to its fork
    void block_accepted(fc::time_point now = fc::time_point::now());
    /// caches @p item as advertised; one already cached keeps its propagation data and its age, and counts as advertised
    void cache_message(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                       fc::time_point now = fc::time_point::now());
    /// caches @p item, which is not advertised: the byte bound drops it before any advertised item.  One already cached
    /// is left as it is
    void cache_unadvertised_message(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                                    fc::time_point now = fc::time_point::now());
    /// caches @p item as advertised and as if received @p now, so it stays for another cache duration; one already cached
    /// keeps its propagation data
    void refresh_message(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                         fc::time_point now = fc::time_point::now());
    smart_ptr_type get_item(const message_hash_type& message_hash) const;
    bool contains_item(const message_hash_type& message_hash) const;
    smart_ptr_type get_item_by_contents_hash(const message_hash_type& message_hash) const;
    bool contains_item_by_contents_hash(const message_hash_type& message_hash) const;
    message_propagation_data get_message_propagation_data(const fc::uint160_t& message_contents_hash) const;
    size_t size() const { return _message_cache.size(); }
    /// what the items held count against the byte bound; 0 in a cache without one
    size_t bytes() const { return _bytes; }
  };

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::expire(fc::time_point now)
  {
    if (_lifetime == fc::microseconds())
      return;
    auto& idx = _message_cache.template get<time_index>();
    const auto end = idx.lower_bound(now - _lifetime);
    for (auto iter = idx.begin(); iter != end;)
      iter = erase_item(idx, iter);
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::keep_within_byte_bound()
  {
    auto& idx = _message_cache.template get<byte_bound_index>();
    while (_bytes > _max_bytes && !idx.empty())
      erase_item(idx, idx.begin());
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::block_accepted(fc::time_point now)
  {
    ++block_clock;
    if (_lifetime != fc::microseconds())
      expire(now);
    else if (block_clock > cache_duration_in_blocks)
    {
      auto& idx = _message_cache.template get<block_clock_index>();
      const auto end = idx.lower_bound(block_clock - cache_duration_in_blocks);
      for (auto iter = idx.begin(); iter != end;)
        iter = erase_item(idx, iter);
    }
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::insert(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                                                             fc::time_point now, bool advertised)
  {
    expire(now);
    const size_t bytes = _max_bytes != 0 ? get_item_size(item) : 0;
    const auto [iter, inserted] = _message_cache.insert(message_info(item, block_clock, now, bytes, advertised, propagation_data));
    if (inserted)
    {
      _bytes += bytes;
      keep_within_byte_bound();
    }
    else if (advertised && !iter->advertised)
      _message_cache.modify(iter, [](message_info& info) { info.advertised = true; });
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::cache_message(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                                                                    fc::time_point now)
  {
    insert(item, propagation_data, now, true);
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::cache_unadvertised_message(const smart_ptr_type& item,
                                                                                 const message_propagation_data& propagation_data,
                                                                                 fc::time_point now)
  {
    insert(item, propagation_data, now, false);
  }

  template <typename smart_ptr_type>
  void blockchain_tied_message_cache<smart_ptr_type>::refresh_message(const smart_ptr_type& item, const message_propagation_data& propagation_data,
                                                                      fc::time_point now)
  {
    expire(now);
    auto& idx = _message_cache.template get<message_hash_index>();
    if (const auto iter = idx.find(get_message_hash().get_message_hash_from_item(item)); iter != idx.end())
      idx.modify(iter, [this, now](message_info& info) { info.block_clock_when_received = block_clock; info.time_when_received = now; info.advertised = true; });
    else
      cache_message(item, propagation_data, now);
  }

  template <typename smart_ptr_type>
  smart_ptr_type blockchain_tied_message_cache<smart_ptr_type>::get_item(const message_hash_type& message_hash) const
  {
    const auto& idx = _message_cache.template get<message_hash_index>();
    if (const auto iter = idx.find(message_hash); iter != idx.end())
      return iter->item;
    FC_THROW_EXCEPTION(fc::key_not_found_exception, "Requested message not in cache");
  }

  template <typename smart_ptr_type>
  bool blockchain_tied_message_cache<smart_ptr_type>::contains_item(const message_hash_type& message_hash) const
  {
    const auto& idx = _message_cache.template get<message_hash_index>();
    return idx.find(message_hash) != idx.end();
  }

  template <typename smart_ptr_type>
  smart_ptr_type blockchain_tied_message_cache<smart_ptr_type>::get_item_by_contents_hash(const message_hash_type& message_contents_hash) const
  {
    const auto& idx = _message_cache.template get<message_contents_hash_index>();
    if (const auto iter = idx.find(message_contents_hash); iter != idx.end())
      return iter->item;
    FC_THROW_EXCEPTION(fc::key_not_found_exception, "Requested message not in cache");
  }

  template <typename smart_ptr_type>
  bool blockchain_tied_message_cache<smart_ptr_type>::contains_item_by_contents_hash(const message_hash_type& message_contents_hash) const
  {
    const auto& idx = _message_cache.template get<message_contents_hash_index>();
    return idx.find(message_contents_hash) != idx.end();
  }

  template <typename smart_ptr_type>
  message_propagation_data blockchain_tied_message_cache<smart_ptr_type>::get_message_propagation_data(const fc::uint160_t& hash_of_message_contents_to_lookup) const
  {
    const auto& idx = _message_cache.template get<message_contents_hash_index>();
    if (hash_of_message_contents_to_lookup != fc::uint160_t())
    {
      if (const auto iter = idx.find(hash_of_message_contents_to_lookup); iter != idx.end())
        return iter->propagation_data;
    }
    FC_THROW_EXCEPTION(fc::key_not_found_exception, "Requested message not in cache");
  }

} } // graphene::net
