/*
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
#pragma once
#include <boost/iterator/iterator_facade.hpp>

#include <fc/network/ip.hpp>
#include <fc/time.hpp>
#include <fc/io/enum_type.hpp>
#include <fc/reflect/reflect.hpp>
#include <fc/reflect/variant.hpp>
#include <fc/exception/exception.hpp>
#include <fc/io/raw.hpp>

#include <functional>

namespace graphene { namespace net {

  enum potential_peer_last_connection_disposition
  {
    never_attempted_to_connect,
    last_connection_failed,
    last_connection_rejected,
    last_connection_handshaking_failed,
    last_connection_succeeded
  };

  struct potential_peer_record
  {
    fc::ip::endpoint                  endpoint;
    fc::time_point_sec                last_seen_time;
    fc::optional<fc::time_point_sec>  last_failed_time;
    fc::enum_type<uint8_t,potential_peer_last_connection_disposition> last_connection_disposition;
    fc::time_point_sec                last_connection_attempt_time;
    uint32_t                          number_of_successful_connection_attempts;
    uint32_t                          number_of_failed_connection_attempts;
    fc::optional<fc::exception>       last_error;
    /// the address of the peer that gave us the endpoint, none for an endpoint we came to know otherwise (configured,
    /// dialed); the one given when the record is first stored is kept
    fc::optional<fc::ip::address>     source;
    /// when this node last learned of the endpoint, by its own clock: set by update_entry(), never taken from a peer
    fc::time_point_sec                last_learned_time;
    /// when an outbound connection of ours to the endpoint last completed the hello exchange, was last found active by
    /// the periodic refresh or last closed without a failure after doing so, by our clock; none while the record is
    /// unverified (see is_verified())
    fc::time_point_sec                last_verified_time;
    /// dials of ours to the endpoint that failed since a connection to it was last held for the refresh interval
    /// (record_verified_connection())
    uint32_t                          number_of_failed_dials_since_verified = 0;

    potential_peer_record() :
      number_of_successful_connection_attempts(0),
    number_of_failed_connection_attempts(0){}

    potential_peer_record(fc::ip::endpoint endpoint,
                          fc::time_point_sec last_seen_time = fc::time_point_sec(),
                          potential_peer_last_connection_disposition last_connection_disposition = never_attempted_to_connect) :
      endpoint(endpoint),
      last_seen_time(last_seen_time),
      last_connection_disposition(last_connection_disposition),
      number_of_successful_connection_attempts(0),
      number_of_failed_connection_attempts(0)
    {} 
  };

  /// Whether @p record is verified now: it holds a last_verified_time less than GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC
  /// old.  A record that is not, the database counts as unverified
  bool is_verified(const potential_peer_record& record);
  /// Notes in @p record that an outbound connection of ours to its endpoint completed the hello exchange, now, or
  /// closed without a failure after it, or was active at shutdown: it is verified, its failed dials kept, so a
  /// connection closed for a failure after its hello still counts as one
  void record_completed_hello(potential_peer_record& record);
  /// Notes in @p record that an outbound connection of ours to its endpoint works, now: it has been active for the
  /// periodic refresh interval.  It is verified, its failed dials cleared
  void record_verified_connection(potential_peer_record& record);
  /// Notes in @p record a dial of ours to its endpoint that failed, refused, rejected, closed before its hello exchange
  /// completed or closed for a failure after it: after GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS in a row since
  /// one last worked it is verified no longer
  void record_failed_dial(potential_peer_record& record);
  /// Whether the record of an active outbound connection of ours is due for record_verified_connection(): its time
  /// verified is @p interval_sec old or more, or it holds none
  bool is_due_for_verified_refresh(const potential_peer_record& record, uint32_t interval_sec);

  /**
   * A copy of @p error small enough to keep in a peer record, as a connection's closing reason or in the
   * closing_connection_message sent to a peer (its depth is in the serializer's recursion limit): the text of its
   * messages cut to GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH bytes in one message, its name, what() and log context
   * strings to GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH bytes, its code kept and its extensions dropped.  An error
   * already that small (one message, scalar arguments, no extensions) is returned as it is.
   */
  fc::exception bounded_peer_error(const fc::exception& error);

  namespace detail
  {
    class peer_database_impl;

    class peer_database_iterator_impl;
    class peer_database_iterator : public boost::iterator_facade<peer_database_iterator, const potential_peer_record, boost::forward_traversal_tag>
    {
    public:
      peer_database_iterator();
      ~peer_database_iterator();
      explicit peer_database_iterator(peer_database_iterator_impl* impl);
      peer_database_iterator( const peer_database_iterator& c );

    private:
      friend class boost::iterator_core_access;
      void increment();
      bool equal(const peer_database_iterator& other) const;
      const potential_peer_record& dereference() const;
    private:      
      std::unique_ptr<peer_database_iterator_impl> my;
    };
  }


  class peer_database
  {
  public:
    peer_database();
    ~peer_database();

    /// Loads the records of @p databaseFilename.  Of more than GRAPHENE_NET_MAX_PEERDB_SIZE, the verified ones are kept
    /// first, then those we dialed, then those learned most recently, each source group and network at most its share
    /// as update_entry() keeps it; a file larger than GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE is not parsed.  A
    /// record with no time learned or one ahead of now, as an older build wrote it, counts as learned at the earlier of
    /// its last_seen_time and last_connection_attempt_time that is not ahead of now, or at the oldest time with neither
    /// (one second past the epoch, which is kept when the record is written and loaded again), so it loads after the
    /// records learned at a past time and is the first unverified one evicted
    void open(const fc::path& databaseFilename);
    void close();
    void clear();

    void erase(const fc::ip::endpoint& endpointToErase);

    /// Stores @p updatedRecord, its last_error cut by bounded_peer_error(), its last_seen_time and last_verified_time no
    /// later than now and the latter cleared once it is not verified (as open() loads the records); records verified
    /// too long ago are unverified from then on.  The stored record keeps the source it was first stored with; its
    /// last_learned_time is now when it is new, or when its last_seen_time advanced and @p updatedRecord's source is not
    /// of the stored source's network (GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK), else the stored one.  The database never holds more than
    /// GRAPHENE_NET_MAX_PEERDB_SIZE records: a new endpoint past that takes the place of one the eviction guard doesn't
    /// keep, an unverified one learned least recently first, then a verified one verified least recently; one that is
    /// unverified itself takes a verified place only while fewer than GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS
    /// unverified records are held, and a verified one an unverified place only while more are.  A new endpoint the
    /// guard keeps takes any place the guard doesn't keep.  A new unverified endpoint from a source whose group already
    /// holds GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE such records, or whose network
    /// GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK, takes the place of the one of them learned least recently
    /// that the guard doesn't keep.  With no place it is dropped.
    void update_entry(const potential_peer_record& updatedRecord);
    /// Endpoints @p guard returns true for are never evicted to make room (those we are connected to, those the
    /// operator configured), and a new one takes any place the guard doesn't keep; it is called during update_entry().
    /// It lets no record in past the bounds
    void set_eviction_guard(std::function<bool(const fc::ip::endpoint&)> guard);
    potential_peer_record lookup_or_create_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup);
    fc::optional<potential_peer_record> lookup_entry_for_endpoint(const fc::ip::endpoint& endpointToLookup);

    /// Remembers an endpoint of this node itself.  Its entry is removed now, later inserts of it are
    /// dropped, and it is neither loaded from nor written to the database file.
    /// Returns true if the endpoint was not already known.
    bool add_own_endpoint(const fc::ip::endpoint& own_endpoint);
    bool is_own_endpoint(const fc::ip::endpoint& endpoint) const;

    typedef detail::peer_database_iterator iterator;
    iterator begin() const;
    iterator end() const;
    size_t size() const;
  private:
    std::unique_ptr<detail::peer_database_impl> my;
  };

} } // end namespace graphene::net

FC_REFLECT_ENUM(graphene::net::potential_peer_last_connection_disposition, (never_attempted_to_connect)(last_connection_failed)(last_connection_rejected)(last_connection_handshaking_failed)(last_connection_succeeded))
FC_REFLECT(graphene::net::potential_peer_record, (endpoint)(last_seen_time)(last_failed_time)(last_connection_disposition)(last_connection_attempt_time)(number_of_successful_connection_attempts)(number_of_failed_connection_attempts)(last_error)(source)(last_learned_time)(last_verified_time)(number_of_failed_dials_since_verified) )
