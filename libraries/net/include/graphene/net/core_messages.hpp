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
#pragma once

#include <graphene/net/config.hpp>
#include <hive/protocol/block.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/full_transaction.hpp>

#include <fc/crypto/ripemd160.hpp>
#include <fc/crypto/elliptic.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/network/ip.hpp>
#include <fc/reflect/reflect.hpp>
#include <fc/time.hpp>
#include <fc/variant_object.hpp>
#include <fc/exception/exception.hpp>
#include <fc/io/enum_type.hpp>

#include <vector>

namespace graphene { namespace net {
  using hive::protocol::signed_transaction;
  using hive::protocol::block_id_type;
  using hive::protocol::transaction_id_type;
  using hive::protocol::signed_block;
  using hive::chain::full_block_type;
  using hive::chain::full_transaction_type;

  typedef fc::ecc::public_key_data node_id_t;
  typedef fc::ripemd160 item_hash_t;
  struct item_id
  {
      uint32_t      item_type;
      item_hash_t   item_hash;

      item_id() {}
      item_id(uint32_t type, const item_hash_t& hash) :
        item_type(type),
        item_hash(hash)
      {}
      bool operator==(const item_id& other) const
      {
        return item_type == other.item_type &&
               item_hash == other.item_hash;
      }
  };

  /**
   * The hasher of every hashed container or index keyed by item ids (item_hash_t, item_id, block or transaction
   * ids) in the p2p code.  Those ids come from peers, and std::hash<fc::ripemd160> is just an id's first 8 bytes,
   * so a peer could send any number of ids that land in one bucket and make each lookup scan them all.  This is
   * SipHash-1-3 over the whole id, keyed once per process with random bytes, so a peer can't choose ids that collide.
   */
  struct p2p_item_hash
  {
    size_t operator()(const item_hash_t& hash) const;
    size_t operator()(const item_id& item) const;
  };

  /**
   * The hasher of the peer database's endpoint index.  Peers tell us endpoints, and std::hash<fc::ip::endpoint> is
   * computable from the endpoint alone; this is SipHash-1-3 over the address family, address and port under the
   * per-process key of p2p_item_hash.  Bucket order is process-specific, so such an index is only searched.
   */
  struct p2p_endpoint_hash
  {
    size_t operator()(const fc::ip::endpoint& endpoint) const;
  };

  enum core_message_type_enum
  {
    trx_message_type                                    = 1000,
    block_message_type                                  = 1001,
    compressed_block_message_type                       = 1002,
    core_message_type_first                             = 5000,
    item_ids_inventory_message_type                     = 5001,
    blockchain_item_ids_inventory_message_type          = 5002,
    fetch_blockchain_item_ids_message_type              = 5003,
    fetch_items_message_type                            = 5004,
    item_not_available_message_type                     = 5005,
    legacy_hello_message_type                           = 5006,
    connection_accepted_message_type                    = 5007,
    legacy_connection_rejected_message_type             = 5008,
    address_request_message_type                        = 5009,
    legacy_address_message_type                         = 5010,
    closing_connection_message_type                     = 5011,
    current_time_request_message_type                   = 5012,
    current_time_reply_message_type                     = 5013,
    legacy_check_firewall_message_type                  = 5014,
    legacy_check_firewall_reply_message_type            = 5015,
    get_current_connections_request_message_type        = 5016,
    get_current_connections_reply_message_type          = 5017,
    hello_message_type                                  = 5018,
    connection_rejected_message_type                    = 5019,
    address_message_type                                = 5020,
    check_firewall_message_type                         = 5021,
    check_firewall_reply_message_type                   = 5022,
    item_busy_message_type                              = 5023,
    core_message_type_last                              = 5099
  };

  const uint32_t core_protocol_version = GRAPHENE_NET_PROTOCOL_VERSION;

  struct trx_message
  {
    static const core_message_type_enum type;

    std::shared_ptr<full_transaction_type> full_transaction;
    trx_message() {}
    trx_message(const std::shared_ptr<full_transaction_type>& full_transaction) :
      full_transaction(full_transaction)
    {}
  };

  struct block_message
  {
    static const core_message_type_enum type;

    block_message(){}
    block_message(const std::shared_ptr<full_block_type>& full_block) :
      full_block(full_block)
    {
      assert(full_block); // doesn't make sense to call this with a nullptr
    }

    std::shared_ptr<full_block_type> full_block;
  };

  // though this message looks identical to block_message, it serializes to the
  // zstd-compressed version of the block that we store in the block log.
  // Note that compressed blocks currently behave a little different.  If a
  // source node wants to broadcast a block, it will advertise an uncompressed
  // block message for the block, type 1001, using the message hash that an uncompressed
  // block message would need.  When receiving this inventory, a sink node would
  // request it as an uncompressed block (again, type 1001).  The source node would
  // When the source node sends the block, though, it would see from the protocol version
  // that the sink node understands compressed_block_messages, and it will send a
  // compressed version of that block (type 1002) instead.
  // Nodes will never advertise or request messages of type 1002 directly.
  struct compressed_block_message
  {
    static const core_message_type_enum type;

    compressed_block_message(){}
    compressed_block_message(const std::shared_ptr<full_block_type>& full_block) :
      full_block(full_block)
    {
      assert(full_block); // doesn't make sense to call this with a nullptr
    }

    std::shared_ptr<full_block_type> full_block;
  };

  struct item_ids_inventory_message
  {
    static const core_message_type_enum type;

    uint32_t item_type;
    std::vector<item_hash_t> item_hashes_available;

    item_ids_inventory_message() {}
    item_ids_inventory_message(uint32_t item_type, const std::vector<item_hash_t>& item_hashes_available) :
      item_type(item_type),
      item_hashes_available(item_hashes_available)
    {}
  };

  struct blockchain_item_ids_inventory_message
  {
    static const core_message_type_enum type;

    uint32_t total_remaining_item_count;
    uint32_t item_type;
    std::vector<item_hash_t> item_hashes_available;

    blockchain_item_ids_inventory_message() {}
    blockchain_item_ids_inventory_message(uint32_t total_remaining_item_count,
                                          uint32_t item_type,
                                          const std::vector<item_hash_t>& item_hashes_available) :
      total_remaining_item_count(total_remaining_item_count),
      item_type(item_type),
      item_hashes_available(item_hashes_available)
    {}
  };

  struct fetch_blockchain_item_ids_message
  {
    static const core_message_type_enum type;

    uint32_t item_type;
    std::vector<item_hash_t> blockchain_synopsis;

    fetch_blockchain_item_ids_message() {}
    fetch_blockchain_item_ids_message(uint32_t item_type, const std::vector<item_hash_t>& blockchain_synopsis) :
      item_type(item_type),
      blockchain_synopsis(blockchain_synopsis)
    {}
  };

  struct fetch_items_message
  {
    static const core_message_type_enum type;

    uint32_t item_type;
    std::vector<item_hash_t> items_to_fetch;

    fetch_items_message() {}
    fetch_items_message(uint32_t item_type, const std::vector<item_hash_t>& items_to_fetch) :
      item_type(item_type),
      items_to_fetch(items_to_fetch)
    {}
  };

  struct item_not_available_message
  {
    static const core_message_type_enum type;

    item_id requested_item;

    item_not_available_message() {}
    item_not_available_message(const item_id& requested_item) :
      requested_item(requested_item)
    {}
  };

  /**
   * The answer to a request for a transaction the peer has but won't queue now, because the replies already waiting
   * for its send queue to us are at their limit: ask again later.  Sent only to a node that says in its hello that it
   * understands it (GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY); others are answered item_not_available
   */
  struct item_busy_message
  {
    static const core_message_type_enum type;

    item_id requested_item;

    item_busy_message() {}
    item_busy_message(const item_id& requested_item) :
      requested_item(requested_item)
    {}
  };

  //////////////////////////////////////////////////////////////////////////////
  // Legacy message types (IPv4-only wire format, using legacy_address/legacy_endpoint)
  //////////////////////////////////////////////////////////////////////////////

  struct legacy_hello_message
  {
    static const core_message_type_enum type;

    std::string                user_agent;
    uint32_t                   core_protocol_version;
    fc::ip::legacy_address     inbound_address;
    uint16_t                   inbound_port;
    uint16_t                   outbound_port;
    node_id_t                  node_public_key;
    fc::ecc::compact_signature signed_shared_secret;
    fc::variant_object         user_data;

    legacy_hello_message() {}
    legacy_hello_message(const std::string& user_agent,
                         uint32_t core_protocol_version,
                         const fc::ip::legacy_address& inbound_address,
                         uint16_t inbound_port,
                         uint16_t outbound_port,
                         const node_id_t& node_public_key,
                         const fc::ecc::compact_signature& signed_shared_secret,
                         const fc::variant_object& user_data) :
      user_agent(user_agent),
      core_protocol_version(core_protocol_version),
      inbound_address(inbound_address),
      inbound_port(inbound_port),
      outbound_port(outbound_port),
      node_public_key(node_public_key),
      signed_shared_secret(signed_shared_secret),
      user_data(user_data)
    {}
  };

  //////////////////////////////////////////////////////////////////////////////
  // New message types (IPv6-aware wire format)
  //////////////////////////////////////////////////////////////////////////////

  struct hello_message
  {
    static const core_message_type_enum type;

    std::string                user_agent;
    uint32_t                   core_protocol_version;
    fc::ip::address            inbound_address;
    uint16_t                   inbound_port;
    uint16_t                   outbound_port;
    node_id_t                  node_public_key;
    fc::ecc::compact_signature signed_shared_secret;
    fc::variant_object         user_data;

    hello_message() {}
    hello_message(const std::string& user_agent,
                  uint32_t core_protocol_version,
                  const fc::ip::address& inbound_address,
                  uint16_t inbound_port,
                  uint16_t outbound_port,
                  const node_id_t& node_public_key,
                  const fc::ecc::compact_signature& signed_shared_secret,
                  const fc::variant_object& user_data) :
      user_agent(user_agent),
      core_protocol_version(core_protocol_version),
      inbound_address(inbound_address),
      inbound_port(inbound_port),
      outbound_port(outbound_port),
      node_public_key(node_public_key),
      signed_shared_secret(signed_shared_secret),
      user_data(user_data)
    {}
  };

  struct connection_accepted_message
  {
    static const core_message_type_enum type;

    connection_accepted_message() {}
  };

  enum class rejection_reason_code { unspecified,
                                     different_chain,
                                     already_connected,
                                     connected_to_self,
                                     not_accepting_connections,
                                     blocked,
                                     invalid_hello_message,
                                     client_too_old,
                                     /// the node holds its limit of connections to the peer's host; the dialer counts it
                                     /// as a failed attempt and backs off, as an older node does with any code it doesn't know
                                     too_many_connections_from_host };

  struct legacy_connection_rejected_message
  {
    static const core_message_type_enum type;

    std::string                                   user_agent;
    uint32_t                                      core_protocol_version;
    fc::ip::legacy_endpoint                       remote_endpoint;
    std::string                                   reason_string;
    fc::enum_type<uint8_t, rejection_reason_code> reason_code;

    legacy_connection_rejected_message() {}
    legacy_connection_rejected_message(const std::string& user_agent, uint32_t core_protocol_version,
                                       const fc::ip::legacy_endpoint& remote_endpoint, rejection_reason_code reason_code,
                                       const std::string& reason_string) :
      user_agent(user_agent),
      core_protocol_version(core_protocol_version),
      remote_endpoint(remote_endpoint),
      reason_string(reason_string),
      reason_code(reason_code)
    {}
  };

  struct connection_rejected_message
  {
    static const core_message_type_enum type;

    std::string                                   user_agent;
    uint32_t                                      core_protocol_version;
    fc::ip::endpoint                              remote_endpoint;
    std::string                                   reason_string;
    fc::enum_type<uint8_t, rejection_reason_code> reason_code;

    connection_rejected_message() {}
    connection_rejected_message(const std::string& user_agent, uint32_t core_protocol_version,
                                const fc::ip::endpoint& remote_endpoint, rejection_reason_code reason_code,
                                const std::string& reason_string) :
      user_agent(user_agent),
      core_protocol_version(core_protocol_version),
      remote_endpoint(remote_endpoint),
      reason_string(reason_string),
      reason_code(reason_code)
    {}
  };

  struct address_request_message
  {
    static const core_message_type_enum type;

    address_request_message() {}
  };

  enum class peer_connection_direction { unknown, inbound, outbound };
  enum class firewalled_state { unknown, firewalled, not_firewalled };

  struct legacy_address_info
  {
    fc::ip::legacy_endpoint   remote_endpoint;
    fc::time_point_sec        last_seen_time;
    fc::microseconds          latency;
    node_id_t                 node_id;
    fc::enum_type<uint8_t, peer_connection_direction> direction;
    fc::enum_type<uint8_t, firewalled_state> firewalled;

    legacy_address_info() {}
    legacy_address_info(const fc::ip::legacy_endpoint& remote_endpoint,
                        const fc::time_point_sec last_seen_time,
                        const fc::microseconds latency,
                        const node_id_t& node_id,
                        peer_connection_direction direction,
                        firewalled_state firewalled) :
      remote_endpoint(remote_endpoint),
      last_seen_time(last_seen_time),
      latency(latency),
      node_id(node_id),
      direction(direction),
      firewalled(firewalled)
    {}
  };

  struct address_info
  {
    fc::ip::endpoint          remote_endpoint;
    fc::time_point_sec        last_seen_time;
    fc::microseconds          latency;
    node_id_t                 node_id;
    fc::enum_type<uint8_t, peer_connection_direction> direction;
    fc::enum_type<uint8_t, firewalled_state> firewalled;

    address_info() {}
    address_info(const fc::ip::endpoint& remote_endpoint,
                 const fc::time_point_sec last_seen_time,
                 const fc::microseconds latency,
                 const node_id_t& node_id,
                 peer_connection_direction direction,
                 firewalled_state firewalled) :
      remote_endpoint(remote_endpoint),
      last_seen_time(last_seen_time),
      latency(latency),
      node_id(node_id),
      direction(direction),
      firewalled(firewalled)
    {}
  };

  struct legacy_address_message
  {
    static const core_message_type_enum type;

    std::vector<legacy_address_info> addresses;
  };

  struct address_message
  {
    static const core_message_type_enum type;

    std::vector<address_info> addresses;
  };

  struct closing_connection_message
  {
    static const core_message_type_enum type;

    std::string        reason_for_closing;
    bool               closing_due_to_error;
    fc::oexception     error;

    closing_connection_message() : closing_due_to_error(false) {}
    closing_connection_message(const std::string& reason_for_closing,
                               bool closing_due_to_error = false,
                               const fc::oexception& error = fc::oexception()) :
      reason_for_closing(reason_for_closing),
      closing_due_to_error(closing_due_to_error),
      error(error)
    {}
  };

  struct current_time_request_message
  {
    static const core_message_type_enum type;
    fc::time_point request_sent_time;

    current_time_request_message(){}
    current_time_request_message(const fc::time_point request_sent_time) :
      request_sent_time(request_sent_time)
    {}
  };

  struct current_time_reply_message
  {
    static const core_message_type_enum type;
    fc::time_point request_sent_time;
    fc::time_point request_received_time;
    fc::time_point reply_transmitted_time;

    current_time_reply_message(){}
    current_time_reply_message(const fc::time_point request_sent_time,
                               const fc::time_point request_received_time,
                               const fc::time_point reply_transmitted_time = fc::time_point()) :
      request_sent_time(request_sent_time),
      request_received_time(request_received_time),
      reply_transmitted_time(reply_transmitted_time)
    {}
  };

  struct legacy_check_firewall_message
  {
    static const core_message_type_enum type;
    node_id_t node_id;
    fc::ip::legacy_endpoint endpoint_to_check;
  };

  struct check_firewall_message
  {
    static const core_message_type_enum type;
    node_id_t node_id;
    fc::ip::endpoint endpoint_to_check;
  };

  enum class firewall_check_result
  {
    unable_to_check,
    unable_to_connect,
    connection_successful
  };

  struct legacy_check_firewall_reply_message
  {
    static const core_message_type_enum type;
    node_id_t node_id;
    fc::ip::legacy_endpoint endpoint_checked;
    fc::enum_type<uint8_t, firewall_check_result> result;
  };

  struct check_firewall_reply_message
  {
    static const core_message_type_enum type;
    node_id_t node_id;
    fc::ip::endpoint endpoint_checked;
    fc::enum_type<uint8_t, firewall_check_result> result;
  };

  struct get_current_connections_request_message
  {
    static const core_message_type_enum type;
  };

  struct current_connection_data
  {
    uint32_t           connection_duration; // in seconds
    fc::ip::endpoint   remote_endpoint;
    node_id_t          node_id;
    fc::microseconds   clock_offset;
    fc::microseconds   round_trip_delay;
    fc::enum_type<uint8_t, peer_connection_direction> connection_direction;
    fc::enum_type<uint8_t, firewalled_state> firewalled;
    fc::variant_object user_data;
  };

  struct get_current_connections_reply_message
  {
    static const core_message_type_enum type;
    uint32_t upload_rate_one_minute;
    uint32_t download_rate_one_minute;
    uint32_t upload_rate_fifteen_minutes;
    uint32_t download_rate_fifteen_minutes;
    uint32_t upload_rate_one_hour;
    uint32_t download_rate_one_hour;
    std::vector<current_connection_data> current_connections;
  };

  /**
   * Checks the payload of a hello_message (@p legacy false) or legacy_hello_message (@p legacy true) without
   * decoding it: at most GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE bytes, no string (user_agent, a user_data key or
   * value) declaring more bytes than follow, and user_data with at most GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES
   * entries whose values are all scalars.  Returns nullptr if the payload passes, otherwise what is wrong with it.
   * Bytes after user_data are not looked at, as decoding ignores them too.
   */
  const char* find_hello_payload_problem(const std::vector<char>& payload, bool legacy);

  /**
   * Whether the length or element count @p payload starts with (fc's unsigned_int) is readable and no larger than
   * the bytes after it could hold at @p minimum_element_size bytes an element
   */
  bool leading_count_fits(const std::vector<char>& payload, size_t minimum_element_size);

  /**
   * Reads the reason (its first GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH bytes) and closing_due_to_error of a
   * closing_connection_message payload, without decoding the exception that follows; error is left empty.  Empty if
   * the reason or the flag can't be read.
   */
  fc::optional<closing_connection_message> read_closing_connection_message(const std::vector<char>& payload);

} } // graphene::net

FC_REFLECT_ENUM( graphene::net::core_message_type_enum,
                 (trx_message_type)
                 (block_message_type)
                 (compressed_block_message_type)
                 (core_message_type_first)
                 (item_ids_inventory_message_type)
                 (blockchain_item_ids_inventory_message_type)
                 (fetch_blockchain_item_ids_message_type)
                 (fetch_items_message_type)
                 (item_not_available_message_type)
                 (legacy_hello_message_type)
                 (connection_accepted_message_type)
                 (legacy_connection_rejected_message_type)
                 (address_request_message_type)
                 (legacy_address_message_type)
                 (closing_connection_message_type)
                 (current_time_request_message_type)
                 (current_time_reply_message_type)
                 (legacy_check_firewall_message_type)
                 (legacy_check_firewall_reply_message_type)
                 (get_current_connections_request_message_type)
                 (get_current_connections_reply_message_type)
                 (hello_message_type)
                 (connection_rejected_message_type)
                 (address_message_type)
                 (check_firewall_message_type)
                 (check_firewall_reply_message_type)
                 (item_busy_message_type)
                 (core_message_type_last) )

//FC_REFLECT( graphene::net::trx_message, (full_transaction) )        // explicit serialization
//FC_REFLECT( graphene::net::block_message, (full_block)(block_id) )  // explicit serialization
//FC_REFLECT( graphene::net::compressed_block_message, (full_block)(block_id) )  // explicit serialization

FC_REFLECT( graphene::net::item_id, (item_type)(item_hash) )
FC_REFLECT( graphene::net::item_ids_inventory_message, (item_type)(item_hashes_available) )
FC_REFLECT( graphene::net::blockchain_item_ids_inventory_message, (total_remaining_item_count)
                                                             (item_type)
                                                             (item_hashes_available) )
FC_REFLECT( graphene::net::fetch_blockchain_item_ids_message, (item_type)
                                                         (blockchain_synopsis) )
FC_REFLECT( graphene::net::fetch_items_message, (item_type)
                                           (items_to_fetch) )
FC_REFLECT( graphene::net::item_not_available_message, (requested_item) )
FC_REFLECT( graphene::net::item_busy_message, (requested_item) )

// Legacy messages (IPv4-only wire format)
FC_REFLECT( graphene::net::legacy_hello_message, (user_agent)
                                            (core_protocol_version)
                                            (inbound_address)
                                            (inbound_port)
                                            (outbound_port)
                                            (node_public_key)
                                            (signed_shared_secret)
                                            (user_data) )

// New messages (IPv6-aware wire format)
FC_REFLECT( graphene::net::hello_message, (user_agent)
                                     (core_protocol_version)
                                     (inbound_address)
                                     (inbound_port)
                                     (outbound_port)
                                     (node_public_key)
                                     (signed_shared_secret)
                                     (user_data) )

FC_REFLECT_EMPTY( graphene::net::connection_accepted_message )
FC_REFLECT_ENUM(graphene::net::rejection_reason_code, (unspecified)
                                                 (different_chain)
                                                 (already_connected)
                                                 (connected_to_self)
                                                 (not_accepting_connections)
                                                 (blocked)
                                                 (invalid_hello_message)
                                                 (client_too_old)
                                                 (too_many_connections_from_host))

FC_REFLECT( graphene::net::legacy_connection_rejected_message, (user_agent)
                                                          (core_protocol_version)
                                                          (remote_endpoint)
                                                          (reason_code)
                                                          (reason_string))
FC_REFLECT( graphene::net::connection_rejected_message, (user_agent)
                                                   (core_protocol_version)
                                                   (remote_endpoint)
                                                   (reason_code)
                                                   (reason_string))

FC_REFLECT_EMPTY( graphene::net::address_request_message )
FC_REFLECT_ENUM(graphene::net::peer_connection_direction, (unknown)
                                                     (inbound)
                                                     (outbound))
FC_REFLECT_ENUM(graphene::net::firewalled_state, (unknown)
                                            (firewalled)
                                            (not_firewalled))

FC_REFLECT( graphene::net::legacy_address_info, (remote_endpoint)
                                           (last_seen_time)
                                           (latency)
                                           (node_id)
                                           (direction)
                                           (firewalled) )
FC_REFLECT( graphene::net::address_info, (remote_endpoint)
                                    (last_seen_time)
                                    (latency)
                                    (node_id)
                                    (direction)
                                    (firewalled) )

FC_REFLECT( graphene::net::legacy_address_message, (addresses) )
FC_REFLECT( graphene::net::address_message, (addresses) )

FC_REFLECT( graphene::net::closing_connection_message, (reason_for_closing)
                                                  (closing_due_to_error)
                                                  (error) )

FC_REFLECT(graphene::net::current_time_request_message, (request_sent_time))
FC_REFLECT(graphene::net::current_time_reply_message, (request_sent_time)
                                                 (request_received_time)
                                                 (reply_transmitted_time))
FC_REFLECT_ENUM(graphene::net::firewall_check_result, (unable_to_check)
                                                 (unable_to_connect)
                                                 (connection_successful))

FC_REFLECT(graphene::net::legacy_check_firewall_message, (node_id)(endpoint_to_check))
FC_REFLECT(graphene::net::check_firewall_message, (node_id)(endpoint_to_check))
FC_REFLECT(graphene::net::legacy_check_firewall_reply_message, (node_id)(endpoint_checked)(result))
FC_REFLECT(graphene::net::check_firewall_reply_message, (node_id)(endpoint_checked)(result))

FC_REFLECT_EMPTY(graphene::net::get_current_connections_request_message)
FC_REFLECT(graphene::net::current_connection_data, (connection_duration)
                                              (remote_endpoint)
                                              (node_id)
                                              (clock_offset)
                                              (round_trip_delay)
                                              (connection_direction)
                                              (firewalled)
                                              (user_data))
FC_REFLECT(graphene::net::get_current_connections_reply_message, (upload_rate_one_minute)
                                                            (download_rate_one_minute)
                                                            (upload_rate_fifteen_minutes)
                                                            (download_rate_fifteen_minutes)
                                                            (upload_rate_one_hour)
                                                            (download_rate_one_hour)
                                                            (current_connections))

