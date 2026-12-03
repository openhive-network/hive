/*
 * Copyright (c) 2020-2026 Hive blockchain community contributors.
 * Hive is a decentralized, open-source blockchain project maintained by its community.
 *
 * Copyright (c) 2015 Cryptonomex, Inc., and contributors.
 *
 * The MIT License
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include <boost/multi_index_container.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/ranked_index.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/tag.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <unordered_set>
#include <utility>

#include <fc/io/raw.hpp>
#include <fc/io/raw_variant.hpp>
#include <fc/log/logger.hpp>
#include <fc/io/json.hpp>
#include <fc/thread/future.hpp>
#include <fc/thread/thread.hpp>

#include <graphene/net/peer_database.hpp>
#include <graphene/net/config.hpp>
#include <graphene/net/node.hpp>
#include <graphene/net/core_messages.hpp>

namespace graphene { namespace net {
  namespace
  {
    /// @p text cut to at most @p max_length bytes, not inside a UTF-8 sequence
    std::string cut_text(const std::string& text, size_t max_length)
    {
      if (text.size() <= max_length)
        return text;
      size_t length = max_length;
      for (int stepped_back = 0; stepped_back < 3 && length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80; ++stepped_back)
        --length;
      return text.substr(0, length);
    }

    bool is_short_field(const std::string& field)
    {
      return field.size() <= GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH;
    }

    /// whether @p error is small enough to keep as it is: one message of at most 16 scalar arguments whose strings fit
    /// the text limit with its format, short fields, no extensions.  What bounded_peer_error() returns is, so bounding
    /// twice changes nothing
    bool is_bounded_peer_error(const fc::exception& error)
    {
      if (error.get_log().size() != 1 || error.get_extensions().size() != 0 ||
          std::strlen(error.name()) > GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH ||
          std::strlen(error.what()) > GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH)
        return false;
      const fc::log_message& message = error.get_log().front();
      const fc::log_context& context = message.get_context();
      if (!is_short_field(context.get_file()) || !is_short_field(context.get_method()) ||
          !is_short_field(context.get_host_name()) || !is_short_field(context.get_thread_name()) ||
          !is_short_field(context.get_task_name()) || !is_short_field(context.get_context()))
        return false;
      const size_t max_arguments = 16;
      if (message.get_data().size() > max_arguments)
        return false;
      size_t text_length = message.get_format().size();
      for (const fc::variant_object::entry& argument : message.get_data())
      {
        if (argument.value().is_object() || argument.value().is_array() || argument.value().is_blob())
          return false;
        text_length += argument.key().size();
        if (argument.value().is_string())
          text_length += argument.value().get_string().size();
      }
      return text_length <= GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH + GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH;
    }

    fc::log_context bounded_log_context(const fc::log_context& context)
    {
      fc::mutable_variant_object fields;
      fields("level", fc::variant(context.get_log_level()))
            ("file", cut_text(context.get_file(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH))
            ("line", context.get_line_number())
            ("method", cut_text(context.get_method(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH))
            ("hostname", cut_text(context.get_host_name(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH))
            ("thread_name", cut_text(context.get_thread_name(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH))
            ("task_name", cut_text(context.get_task_name(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH))
            ("timestamp", context.get_timestamp());
      if (!context.get_context().empty())
        fields("context", cut_text(context.get_context(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH));
      return fc::log_context(fc::variant(fields));
    }

    /// @p record seen no later than now: a time a peer gave us may lie ahead, and would keep the record from ever being
    /// the least recently seen one (eviction_order)
    void clamp_last_seen_time(potential_peer_record& record)
    {
      record.last_seen_time = std::min(record.last_seen_time, fc::time_point_sec(fc::time_point::now()));
    }

    /// the time learned of a record that has no other: the oldest one, and not the epoch, which reads as no time
    /// learned, so it is kept when the record is written and loaded again
    const fc::time_point_sec oldest_learned_time(1);

    /// @p record learned no later than @p now.  A record an older build wrote has no time learned, and one may hold a
    /// time ahead: it counts as learned at the earlier of its last_seen_time (a peer's word) and
    /// last_connection_attempt_time (our clock), each taken only when it is not ahead of @p now, or at
    /// oldest_learned_time with neither, so it sorts after every record learned at a past time and is evicted first of
    /// the unverified ones.  Called before clamp_last_seen_time()
    void clamp_last_learned_time(potential_peer_record& record, fc::time_point_sec now)
    {
      if (record.last_learned_time != fc::time_point_sec() && record.last_learned_time <= now)
        return;
      record.last_learned_time = fc::time_point_sec();
      for (const fc::time_point_sec time : { record.last_seen_time, record.last_connection_attempt_time })
        if (time != fc::time_point_sec() && time <= now &&
            (record.last_learned_time == fc::time_point_sec() || time < record.last_learned_time))
          record.last_learned_time = time;
      if (record.last_learned_time == fc::time_point_sec())
        record.last_learned_time = oldest_learned_time;
    }

    /// @p record verified no later than @p now, and holding no time verified once it is not verified
    void clamp_last_verified_time(potential_peer_record& record, fc::time_point_sec now)
    {
      record.last_verified_time = std::min(record.last_verified_time, now);
      if (!is_verified(record))
        record.last_verified_time = fc::time_point_sec();
    }

    /// whether @p record holds a time verified.  The indexes order by this, which no clock moves: a record whose time
    /// verified grew too old is cleared by unverify_expired() before the database decides by it
    bool holds_verified_time(const potential_peer_record& record)
    {
      return record.last_verified_time != fc::time_point_sec();
    }

    /// whether we dialed the endpoint of @p record, by our clock, at or before @p now
    bool was_dialed(const potential_peer_record& record, fc::time_point_sec now)
    {
      return record.last_connection_attempt_time != fc::time_point_sec() && record.last_connection_attempt_time <= now;
    }

    /// whether @p record counts against its source group's and network's shares (GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE,
    /// GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK)
    bool counts_against_share(const potential_peer_record& record)
    {
      return record.source.valid() && !holds_verified_time(record);
    }

    /// the first @p ipv4_prefix_length bits of @p source if it is an IPv4 address (an IPv4-mapped IPv6 address counts as
    /// the IPv4 address it maps), its first @p ipv6_prefix_length bits if it is an IPv6 one; both whole bytes
    fc::ip::address source_prefix_of(const fc::ip::address& source, unsigned ipv4_prefix_length, unsigned ipv6_prefix_length)
    {
      if (source.is_ipv4() || source.is_ipv4_mapped_ipv6())
      {
        const uint32_t ipv4 = source.is_ipv4() ? uint32_t(source) : uint32_t(source.to_ipv4_address());
        return fc::ip::address(ipv4 & ~(0xFFFFFFFFu >> ipv4_prefix_length));
      }
      std::array<uint8_t, 16> prefix;
      std::copy(source.get_ipv6().addr.begin(), source.get_ipv6().addr.end(), prefix.begin());
      std::fill(prefix.begin() + ipv6_prefix_length / 8, prefix.end(), uint8_t(0));
      return fc::ip::address(fc::ip::ipv6_address(prefix));
    }

    /// the group the records from @p source are counted in for GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE: an IPv4 /24,
    /// the GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH prefix of an IPv6 address
    fc::ip::address source_group_of(const fc::ip::address& source)
    {
      static_assert(GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH % 8 == 0 && GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH <= 128,
                    "the IPv6 host prefix is whole bytes of an address");
      return source_prefix_of(source, 24, GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH);
    }

    /// the network the records from @p source are counted in for GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK: an
    /// IPv4 /16, the GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH prefix of an IPv6 address
    fc::ip::address source_network_of(const fc::ip::address& source)
    {
      static_assert(GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH % 8 == 0 &&
                    GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH <= GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH,
                    "the IPv6 source network is whole bytes of an address and holds the host prefix");
      return source_prefix_of(source, 16, GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH);
    }

    /// stands for the first verified record in eviction_order, which eviction_index::lower_bound() finds by it
    struct first_verified_record {};

    /// the order records are evicted in: the unverified ones first, learned least recently (by our clock) first, then
    /// the verified ones, verified least recently first; the lower endpoint first of those at one second.  Compared
    /// member by member: fc::ip types convert implicitly to uint32_t and strings, which std::pair and std::tuple would
    /// compare by
    struct eviction_order
    {
      bool operator()(const potential_peer_record& lhs, const potential_peer_record& rhs) const
      {
        const bool lhs_verified = holds_verified_time(lhs);
        if (lhs_verified != holds_verified_time(rhs))
          return !lhs_verified;
        const fc::time_point_sec lhs_time = lhs_verified ? lhs.last_verified_time : lhs.last_learned_time;
        const fc::time_point_sec rhs_time = lhs_verified ? rhs.last_verified_time : rhs.last_learned_time;
        if (lhs_time != rhs_time)
          return lhs_time < rhs_time;
        return lhs.endpoint < rhs.endpoint;
      }
      bool operator()(const potential_peer_record& record, first_verified_record) const
      {
        return !holds_verified_time(record);
      }
      bool operator()(first_verified_record, const potential_peer_record&) const
      {
        return false;
      }
    };

    /// the records counted against a share before the others, by source prefix, each prefix's learned least recently
    /// first (all of them unverified, so in eviction order)
    struct source_share_key
    {
      bool counted;
      fc::ip::address prefix;
      fc::time_point_sec last_learned_time;
      fc::ip::endpoint endpoint;
    };

    /// keys a record by the prefix @p PrefixOf gives of its source
    template<fc::ip::address (*PrefixOf)(const fc::ip::address&)>
    struct source_share_of
    {
      typedef source_share_key result_type;
      result_type operator()(const potential_peer_record& record) const
      {
        if (!counts_against_share(record))
          return result_type{false, fc::ip::address(), record.last_learned_time, record.endpoint};
        return result_type{true, PrefixOf(*record.source), record.last_learned_time, record.endpoint};
      }
    };

    /// also compares a key with a source prefix (a counted key of that prefix), which share_of() searches by
    struct source_share_order
    {
      bool operator()(const source_share_key& lhs, const source_share_key& rhs) const
      {
        if (lhs.counted != rhs.counted)
          return rhs.counted;
        if (lhs.prefix < rhs.prefix)
          return true;
        if (rhs.prefix < lhs.prefix)
          return false;
        if (lhs.last_learned_time != rhs.last_learned_time)
          return lhs.last_learned_time < rhs.last_learned_time;
        return lhs.endpoint < rhs.endpoint;
      }
      bool operator()(const source_share_key& key, const fc::ip::address& prefix) const
      {
        return !key.counted || key.prefix < prefix;
      }
      bool operator()(const fc::ip::address& prefix, const source_share_key& key) const
      {
        return key.counted && prefix < key.prefix;
      }
    };
  }

  bool is_verified(const potential_peer_record& record)
  {
    return holds_verified_time(record) &&
           fc::time_point_sec(fc::time_point::now()) < record.last_verified_time + GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC;
  }

  void record_completed_hello(potential_peer_record& record)
  {
    record.last_verified_time = fc::time_point::now();
  }

  void record_verified_connection(potential_peer_record& record)
  {
    record.last_verified_time = fc::time_point::now();
    record.number_of_failed_dials_since_verified = 0;
  }

  void record_failed_dial(potential_peer_record& record)
  {
    if (record.number_of_failed_dials_since_verified < std::numeric_limits<uint32_t>::max())
      ++record.number_of_failed_dials_since_verified;
    if (record.number_of_failed_dials_since_verified >= GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS)
      record.last_verified_time = fc::time_point_sec();
  }

  bool is_due_for_verified_refresh(const potential_peer_record& record, uint32_t interval_sec)
  {
    return !holds_verified_time(record) || fc::time_point_sec(fc::time_point::now()) >= record.last_verified_time + interval_sec;
  }

  fc::exception bounded_peer_error(const fc::exception& error)
  {
    if (is_bounded_peer_error(error))
      return error;
    std::string text;
    for (const fc::log_message& message : error.get_log())
    {
      if (text.size() > GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH)
        break;
      text += message.get_message();
    }
    const fc::log_context context = error.get_log().empty() ? fc::log_context(fc::log_level::info, __FILE__, __LINE__, __func__)
                                                            : bounded_log_context(error.get_log().front().get_context());
    return fc::exception(fc::log_message(context, "${text}", fc::mutable_variant_object("text", cut_text(text, GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH))),
                         error.code(), cut_text(error.name(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH),
                         cut_text(error.what(), GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH));
  }

  namespace detail
  {
    using namespace boost::multi_index;

    class peer_database_impl
    {
    public:

      struct compare_peer_records {
        bool operator()(const potential_peer_record& lhs, const potential_peer_record& rhs) const
        {
          //if neither peer failed to respond, try one that was seen most recently
          if (!lhs.last_failed_time && !rhs.last_failed_time)
          {
            if (lhs.last_seen_time > rhs.last_seen_time)
              return true;
            if (lhs.last_seen_time == rhs.last_seen_time) //use endpoints to ensure ordering stays same for equal times
              return lhs.endpoint < rhs.endpoint;
            else
              return false;
          }
          //if both failed to respond, try one that failed the longest ago
          else if (lhs.last_failed_time && rhs.last_failed_time)
          {
            if (*lhs.last_failed_time < *rhs.last_failed_time)
              return true;
            if (*lhs.last_failed_time == *rhs.last_failed_time) //use endpoints to ensure ordering stays same for equal times
              return lhs.endpoint < rhs.endpoint;
            else
              return false;
          }
          else //if rhs failed and lhs didn't fail, try lhs first since it didn't fail
            return (bool)rhs.last_failed_time;
        }
      };

      struct last_seen_time_index {};
      struct endpoint_index {};
      struct eviction_index {};
      struct source_share_index {};
      struct source_network_share_index {};
      // the endpoint index is keyed (p2p_endpoint_hash), so its bucket order is process-specific: it is only searched,
      // the set is walked by the other indexes
      typedef boost::multi_index_container<potential_peer_record, 
                                           indexed_by<ordered_non_unique<tag<last_seen_time_index>, 
                                                                         identity<potential_peer_record>, 
                                                                         compare_peer_records>,
                                                      hashed_unique<tag<endpoint_index>, 
                                                                    member<potential_peer_record, 
                                                                           fc::ip::endpoint, 
                                                                           &potential_peer_record::endpoint>, 
                                                                    p2p_endpoint_hash>,
                                                      ranked_non_unique<tag<eviction_index>, identity<potential_peer_record>, eviction_order>,
                                                      ordered_non_unique<tag<source_share_index>, source_share_of<source_group_of>,
                                                                         source_share_order>,
                                                      ordered_non_unique<tag<source_network_share_index>, source_share_of<source_network_of>,
                                                                         source_share_order>>> potential_peer_set;

    private:
      potential_peer_set _potential_peer_set;
      std::unordered_set<fc::ip::endpoint> _own_endpoints;
      fc::path _peer_database_filename;

      fc::future<void> _delayed_write_task;
      std::function<bool(const fc::ip::endpoint&)> _eviction_guard;

      bool is_kept(const fc::ip::endpoint& endpoint) const { return _eviction_guard && _eviction_guard(endpoint); }
      bool make_room_for(const potential_peer_record& record);
      /// whether the share of @p record's source group, and that of its network, have a place for it, as open() loads
      bool fits_shares(const potential_peer_record& record);
      void unverify_expired();
      /// the records counted against the share of @p prefix in the index tagged @p Tag, learned least recently first
      template<typename Tag>
      auto share_of(const fc::ip::address& prefix)
      {
        return _potential_peer_set.get<Tag>().equal_range(prefix, source_share_order());
      }
      /// evicts the first record of [@p first, @p last) of the index tagged @p Tag that the guard doesn't keep, for
      /// @p record; false with none
      template<typename Tag, typename Iterator>
      bool evict_first_not_kept(Iterator first, Iterator last, const potential_peer_record& record, const char* from)
      {
        for (Iterator iter = first; iter != last; ++iter)
          if (!is_kept(iter->endpoint))
          {
            dlog("evicting ${evicted} from ${from} for ${endpoint}", ("evicted", iter->endpoint)(from)("endpoint", record.endpoint));
            _potential_peer_set.get<Tag>().erase(iter);
            return true;
          }
        return false;
      }

    public:
      void open(const fc::path& databaseFilename);
      void write();
      void schedule_write();
      void close();
      void clear();
      void erase(const fc::ip::endpoint& endpointToErase);
      void update_entry(const potential_peer_record& updatedRecord);
      void set_eviction_guard(std::function<bool(const fc::ip::endpoint&)> guard);
      potential_peer_record lookup_or_create_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup);
      fc::optional<potential_peer_record> lookup_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup);
      bool add_own_endpoint(const fc::ip::endpoint& own_endpoint);
      bool is_own_endpoint(const fc::ip::endpoint& endpoint) const;

      peer_database::iterator begin() const;
      peer_database::iterator end() const;
      size_t size() const;
    };

    class peer_database_iterator_impl
    {
    public:
      typedef peer_database_impl::potential_peer_set::index<peer_database_impl::last_seen_time_index>::type::iterator last_seen_time_index_iterator;
      last_seen_time_index_iterator _iterator;
      peer_database_iterator_impl(const last_seen_time_index_iterator& iterator) :
        _iterator(iterator)
      {}
    };
    peer_database_iterator::peer_database_iterator( const peer_database_iterator& c ) :
      boost::iterator_facade<peer_database_iterator, const potential_peer_record, boost::forward_traversal_tag>(c){}

    void peer_database_impl::open(const fc::path& peer_database_filename)
    {
      _peer_database_filename = peer_database_filename;
      if (fc::exists(_peer_database_filename))
      {
        try
        {
          _potential_peer_set.clear();
          const uint64_t file_size = fc::file_size(_peer_database_filename);
          if (file_size > GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE)
          {
            wlog("not reading peer database file ${peer_database_filename}: it holds ${size} bytes, more than ${limit}; "
                 "starting with an empty database", ("peer_database_filename", _peer_database_filename)("size", file_size)
                 ("limit", GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE));
            return;
          }
          const fc::variants peer_records = fc::json::from_file(_peer_database_filename, fc::json::format_validation_mode::full).get_array();
          const fc::time_point_sec now(fc::time_point::now());
          std::vector<potential_peer_record> loaded_records;
          loaded_records.reserve(std::min(peer_records.size(), size_t(GRAPHENE_NET_MAX_PEERDB_SIZE)));
          // records are converted one by one so that a single unreadable entry (e.g. an endpoint format
          // this build doesn't understand) costs only that entry, not the whole database
          for (const fc::variant& peer_record : peer_records)
          {
            try
            {
              potential_peer_record record = peer_record.as<potential_peer_record>();
              // older versions kept errors of any size
              if (record.last_error)
                record.last_error = bounded_peer_error(*record.last_error);
              clamp_last_learned_time(record, now);
              clamp_last_seen_time(record);
              clamp_last_verified_time(record, now);
              // older versions stored the node's own addresses, which it would then keep dialing
              if (is_own_endpoint(record.endpoint))
                dlog("dropping own endpoint ${endpoint} from peer database", ("endpoint", record.endpoint));
              // older versions also stored endpoints that no peer may give us; a record has no peer that gave it to
              // us left, so its endpoint is judged as if a node at its own address had
              else if (!accepts_exchanged_address(record.endpoint, record.endpoint.get_address()))
                dlog("dropping ${endpoint} from peer database: it is no endpoint we take from a peer", ("endpoint", record.endpoint));
              else
                loaded_records.push_back(std::move(record));
            }
            catch (const fc::exception& e)
            {
              wlog("skipping unreadable record ${peer_record} in peer database file ${peer_database_filename}: ${e}",
                   (peer_record)("peer_database_filename", _peer_database_filename)("e", e.to_string()));
            }
          }

          // the verified records first, then those we dialed, then those learned most recently
          std::stable_sort(loaded_records.begin(), loaded_records.end(),
                           [now](const potential_peer_record& lhs, const potential_peer_record& rhs) {
                             if (holds_verified_time(lhs) != holds_verified_time(rhs))
                               return holds_verified_time(lhs);
                             if (was_dialed(lhs, now) != was_dialed(rhs, now))
                               return was_dialed(lhs, now);
                             return lhs.last_learned_time > rhs.last_learned_time;
                           });
          for (potential_peer_record& record : loaded_records)
          {
            if (_potential_peer_set.size() >= GRAPHENE_NET_MAX_PEERDB_SIZE)
              break;
            if (fits_shares(record))
              _potential_peer_set.insert(std::move(record));
          }
          if (_potential_peer_set.size() < loaded_records.size())
            ilog("loaded ${loaded} of the ${read} records in peer database file ${peer_database_filename}: the verified ones "
                 "first, then those dialed, then those learned most recently, at most ${per_source} unverified ones from one "
                 "source group and ${per_network} from one network",
                 ("loaded", _potential_peer_set.size())("read", loaded_records.size())
                 ("peer_database_filename", _peer_database_filename)("per_source", GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE)
                 ("per_network", GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK));
        }
        catch (const fc::exception& e)
        {
          elog("error opening peer database file ${peer_database_filename}, starting with a clean database: ${e}",
               ("peer_database_filename", _peer_database_filename)("e", e.to_string()));
        }
      }
    }

    void peer_database_impl::write()
    {
      std::vector<potential_peer_record> peer_records;
      peer_records.reserve(_potential_peer_set.size());
      std::copy(_potential_peer_set.begin(), _potential_peer_set.end(), std::back_inserter(peer_records));
      try
      {
        fc::path peer_database_filename_dir = _peer_database_filename.parent_path();
        if (!fc::exists(peer_database_filename_dir))
          fc::create_directories(peer_database_filename_dir);
        fc::json::save_to_file(peer_records, _peer_database_filename);
      }
      catch (const fc::exception& e)
      {
        elog("error saving peer database to file ${peer_database_filename}", ("peer_database_filename", _peer_database_filename));
      }
    }

    void peer_database_impl::schedule_write()
    {
      // If the write task already been scheduled but hasn't run
      // yet, we don't need to schedule another; the already-scheduled
      // task will get the current changes
      if (_delayed_write_task.valid() && !_delayed_write_task.ready())
        return;

      _delayed_write_task = fc::schedule([this](){ write(); }, fc::time_point::now() + fc::seconds(10), "write_peer_database");
    }

    void peer_database_impl::close()
    {
      try
      {
        _delayed_write_task.cancel_and_wait("peer_database_impl::close()");
      }
      catch (const fc::canceled_exception&)
      {
      }
      catch (const fc::exception& e)
      {
        wlog("Exception thrown while terminating peer_database delayed_write_task, ignoring: ${e}", (e));
      }
      catch (...)
      {
        wlog("Exception thrown while terminating peer_database delayed_write_task, ignoring");
      }

      if (_potential_peer_set.size())
        write();
    }

    void peer_database_impl::clear()
    {
      _potential_peer_set.clear();
    }

    void peer_database_impl::erase(const fc::ip::endpoint& endpointToErase)
    {
      auto iter = _potential_peer_set.get<endpoint_index>().find(endpointToErase);
      if (iter != _potential_peer_set.get<endpoint_index>().end())
        _potential_peer_set.get<endpoint_index>().erase(iter);
      schedule_write();
    }

    void peer_database_impl::update_entry(const potential_peer_record& updatedRecord)
    {
      if (is_own_endpoint(updatedRecord.endpoint))
        return;
      unverify_expired();
      const fc::time_point_sec now(fc::time_point::now());
      potential_peer_record bounded_record = updatedRecord;
      if (bounded_record.last_error)
        bounded_record.last_error = bounded_peer_error(*bounded_record.last_error);
      clamp_last_seen_time(bounded_record);
      clamp_last_verified_time(bounded_record, now);
      auto& endpoint_idx = _potential_peer_set.get<endpoint_index>();
      auto iter = endpoint_idx.find(bounded_record.endpoint);
      if (iter != endpoint_idx.end())
      {
        // a source network giving an endpoint again, from any of its groups, doesn't keep it the freshest
        const bool given_by_its_source_network = iter->source && bounded_record.source &&
                                                 source_network_of(*iter->source) == source_network_of(*bounded_record.source);
        bounded_record.source = iter->source;
        bounded_record.last_learned_time = bounded_record.last_seen_time > iter->last_seen_time && !given_by_its_source_network
                                           ? now : iter->last_learned_time;
        endpoint_idx.modify(iter, [&bounded_record](potential_peer_record& record) { record = std::move(bounded_record); });
      }
      else
      {
        bounded_record.last_learned_time = now;
        if (!make_room_for(bounded_record))
        {
          dlog("not storing ${endpoint}: the peer database, or a share of its source, is full", ("endpoint", bounded_record.endpoint));
          return;
        }
        endpoint_idx.insert(std::move(bounded_record));
      }
      schedule_write();
    }

    bool peer_database_impl::fits_shares(const potential_peer_record& record)
    {
      if (!counts_against_share(record))
        return true;
      const auto group_share = share_of<source_share_index>(source_group_of(*record.source));
      const auto network_share = share_of<source_network_share_index>(source_network_of(*record.source));
      return size_t(std::distance(group_share.first, group_share.second)) < GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE &&
             size_t(std::distance(network_share.first, network_share.second)) < GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK;
    }

    // The verified records are ordered by their time verified in the eviction index, so those verified too long ago
    // are at the front of them
    void peer_database_impl::unverify_expired()
    {
      auto& eviction_idx = _potential_peer_set.get<eviction_index>();
      for (auto iter = eviction_idx.lower_bound(first_verified_record(), eviction_order());
           iter != eviction_idx.end() && !is_verified(*iter);
           iter = eviction_idx.lower_bound(first_verified_record(), eviction_order()))
      {
        dlog("${endpoint} was verified at ${time}, too long ago: it is unverified now", ("endpoint", iter->endpoint)("time", iter->last_verified_time));
        eviction_idx.modify(iter, [](potential_peer_record& record) { record.last_verified_time = fc::time_point_sec(); });
      }
    }

    // The guard is asked about the records at the front of the share or eviction order until one may go, so a call
    // costs at most one guard call per kept record.  Whatever the guard keeps, no record is let in past the bounds
    bool peer_database_impl::make_room_for(const potential_peer_record& record)
    {
      if (counts_against_share(record))
      {
        const auto group_share = share_of<source_share_index>(source_group_of(*record.source));
        if (size_t(std::distance(group_share.first, group_share.second)) >= GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE)
          return evict_first_not_kept<source_share_index>(group_share.first, group_share.second, record,
                                                          "the full share of its source group");
        const auto network_share = share_of<source_network_share_index>(source_network_of(*record.source));
        if (size_t(std::distance(network_share.first, network_share.second)) >= GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK)
          return evict_first_not_kept<source_network_share_index>(network_share.first, network_share.second, record,
                                                                  "the full share of its source network");
      }
      if (_potential_peer_set.size() < GRAPHENE_NET_MAX_PEERDB_SIZE)
        return true;
      auto& eviction_idx = _potential_peer_set.get<eviction_index>();
      const auto first_verified = eviction_idx.lower_bound(first_verified_record(), eviction_order());
      const char* const from = "the full peer database";
      // an endpoint the operator configured, or we are connected to, is always kept
      if (is_kept(record.endpoint))
        return evict_first_not_kept<eviction_index>(eviction_idx.begin(), eviction_idx.end(), record, from);
      const size_t unverified = eviction_idx.rank(first_verified);
      if (holds_verified_time(record))
        return (unverified > GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS &&
                evict_first_not_kept<eviction_index>(eviction_idx.begin(), first_verified, record, from)) ||
               evict_first_not_kept<eviction_index>(first_verified, eviction_idx.end(), record, from);
      if (unverified < GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS)
        return evict_first_not_kept<eviction_index>(first_verified, eviction_idx.end(), record, from);
      return evict_first_not_kept<eviction_index>(eviction_idx.begin(), first_verified, record, from);
    }

    void peer_database_impl::set_eviction_guard(std::function<bool(const fc::ip::endpoint&)> guard)
    {
      _eviction_guard = std::move(guard);
    }

    potential_peer_record peer_database_impl::lookup_or_create_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup)
    {
      auto iter = _potential_peer_set.get<endpoint_index>().find(endpointToLookup);
      if (iter != _potential_peer_set.get<endpoint_index>().end())
        return *iter;
      return potential_peer_record(endpointToLookup);
    }

    fc::optional<potential_peer_record> peer_database_impl::lookup_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup)
    {
      auto iter = _potential_peer_set.get<endpoint_index>().find(endpointToLookup);
      if (iter != _potential_peer_set.get<endpoint_index>().end())
        return *iter;
      return fc::optional<potential_peer_record>();
    }

    bool peer_database_impl::add_own_endpoint(const fc::ip::endpoint& own_endpoint)
    {
      if (!_own_endpoints.insert(own_endpoint).second)
        return false;
      auto& endpoint_idx = _potential_peer_set.get<endpoint_index>();
      auto iter = endpoint_idx.find(own_endpoint);
      if (iter != endpoint_idx.end())
      {
        endpoint_idx.erase(iter);
        schedule_write();
      }
      return true;
    }

    bool peer_database_impl::is_own_endpoint(const fc::ip::endpoint& endpoint) const
    {
      return _own_endpoints.find(endpoint) != _own_endpoints.end();
    }

    peer_database::iterator peer_database_impl::begin() const
    {
      return peer_database::iterator(new peer_database_iterator_impl(_potential_peer_set.get<last_seen_time_index>().begin()));
    }

    peer_database::iterator peer_database_impl::end() const
    {
      return peer_database::iterator(new peer_database_iterator_impl(_potential_peer_set.get<last_seen_time_index>().end()));
    }

    size_t peer_database_impl::size() const
    {
      return _potential_peer_set.size();
    }

    peer_database_iterator::peer_database_iterator()
    {
    }

    peer_database_iterator::~peer_database_iterator()
    {
    }

    peer_database_iterator::peer_database_iterator(peer_database_iterator_impl* impl) :
      my(impl)
    {
    }

    void peer_database_iterator::increment()
    {
      ++my->_iterator;
    }

    bool peer_database_iterator::equal(const peer_database_iterator& other) const
    {
      return my->_iterator == other.my->_iterator;
    }

    const potential_peer_record& peer_database_iterator::dereference() const
    {
      return *my->_iterator;
    }

  } // end namespace detail

  peer_database::peer_database() :
    my(new detail::peer_database_impl)
  {
  }

  peer_database::~peer_database()
  {}

  void peer_database::open(const fc::path& databaseFilename)
  {
    my->open(databaseFilename);
  }

  void peer_database::close()
  {
    my->close();
  }

  void peer_database::clear()
  {
    my->clear();
  }

  void peer_database::erase(const fc::ip::endpoint& endpointToErase)
  {
    my->erase(endpointToErase);
  }

  void peer_database::update_entry(const potential_peer_record& updatedRecord)
  {
    my->update_entry(updatedRecord);
  }

  void peer_database::set_eviction_guard(std::function<bool(const fc::ip::endpoint&)> guard)
  {
    my->set_eviction_guard(std::move(guard));
  }

  potential_peer_record peer_database::lookup_or_create_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup)
  {
    return my->lookup_or_create_entry_for_endpoint(endpointToLookup);
  }

  fc::optional<potential_peer_record> peer_database::lookup_entry_for_endpoint(const fc::ip::endpoint& endpoint_to_lookup)
  {
    return my->lookup_entry_for_endpoint(endpoint_to_lookup);
  }

  bool peer_database::add_own_endpoint(const fc::ip::endpoint& own_endpoint)
  {
    return my->add_own_endpoint(own_endpoint);
  }

  bool peer_database::is_own_endpoint(const fc::ip::endpoint& endpoint) const
  {
    return my->is_own_endpoint(endpoint);
  }

  peer_database::iterator peer_database::begin() const
  {
    return my->begin();
  }

  peer_database::iterator peer_database::end() const
  {
    return my->end();
  }

  size_t peer_database::size() const
  {
    return my->size();
  }

} } // end namespace graphene::net
