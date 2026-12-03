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
#include <graphene/net/core_messages.hpp>
#include <graphene/net/message.hpp>
#include <hive/chain/full_block.hpp>
#include <hive/chain/blockchain_worker_thread_pool.hpp>

#include <hive/siphash/siphash.hpp>

#include <fc/crypto/rand.hpp>

#include <algorithm>
#include <cstring>


namespace graphene { namespace net {

  namespace {

    /// SipHash-1-3 under a key drawn once per process
    uint64_t siphash13(const void* data, size_t length)
    {
      static const hive::siphash::key key = []() {
        hive::siphash::key random_key;
        fc::rand_bytes(reinterpret_cast<char*>(&random_key), sizeof(random_key));
        return random_key;
      }();
      return hive::siphash::siphash13(key, data, length);
    }

    /// Reads a message payload as fc::raw packed it, checking each length against the bytes left before using it
    class payload_reader
    {
    public:
      explicit payload_reader(const std::vector<char>& payload) : _next(payload.data()), _left(payload.size()) {}

      size_t left() const { return _left; }

      bool skip(size_t count)
      {
        if (count > _left)
          return false;
        _next += count;
        _left -= count;
        return true;
      }

      bool read_byte(uint8_t& byte)
      {
        if (!_left)
          return false;
        byte = static_cast<uint8_t>(*_next);
        return skip(1);
      }

      /// an fc::unsigned_int, decoded exactly as fc::raw::unpack() does, so the value is the one fc would use
      bool read_unsigned_int(uint32_t& value)
      {
        uint32_t result = 0, shift = 0, bytes_read = 0;
        uint8_t byte = 0;
        do
        {
          if (!read_byte(byte))
            return false;
          result |= uint32_t(byte & 0x7f) << shift;
          shift += 7;
          ++bytes_read;
        } while ((byte & 0x80) && bytes_read < 5);
        value = result;
        return true;
      }

      /// a string's length; true if the string's bytes follow, which are left unread
      bool read_string_length(uint32_t& length)
      {
        return read_unsigned_int(length) && length <= _left;
      }

      bool skip_string()
      {
        uint32_t length = 0;
        return read_string_length(length) && skip(length);
      }

      const char* next() const { return _next; }

    private:
      const char* _next;
      size_t _left;
    };

    /// skips a scalar value of a packed fc::variant; false for anything else, or one that doesn't fit what is left
    bool skip_scalar_variant(payload_reader& reader)
    {
      uint8_t type = 0;
      if (!reader.read_byte(type))
        return false;
      switch (type)
      {
      case fc::variant::null_type:
        return true;
      case fc::variant::int64_type:
      case fc::variant::uint64_type:
      case fc::variant::double_type:
        return reader.skip(8);
      case fc::variant::bool_type:
        return reader.skip(1);
      case fc::variant::string_type:
        return reader.skip_string();
      default:
        return false;
      }
    }

  } // namespace

  const char* find_hello_payload_problem(const std::vector<char>& payload, bool legacy)
  {
    if (payload.size() > GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE)
      return "hello message too large";
    payload_reader reader(payload);
    if (!reader.skip_string())
      return "malformed user_agent in hello message";

    // core_protocol_version, then inbound_address: a legacy one is an IPv4 address, a new one a family byte and
    // the address
    if (!reader.skip(sizeof(uint32_t)))
      return "truncated hello message";
    size_t address_size = sizeof(uint32_t);
    if (!legacy)
    {
      uint8_t family = 0;
      if (!reader.read_byte(family))
        return "truncated hello message";
      if (family != 0x04 && family != 0x06)
        return "invalid inbound address in hello message";
      address_size = family == 0x04 ? sizeof(fc::ip::ipv4_address::addr) : sizeof(fc::ip::ipv6_address::addr);
    }
    // inbound_port, outbound_port, node_public_key, signed_shared_secret
    if (!reader.skip(address_size + 2 * sizeof(uint16_t) + sizeof(node_id_t) + sizeof(fc::ecc::compact_signature)))
      return "truncated hello message";

    uint32_t entries = 0;
    if (!reader.read_unsigned_int(entries))
      return "truncated hello message";
    if (entries > GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES)
      return "too many user_data entries in hello message";
    for (uint32_t i = 0; i < entries; ++i)
    {
      if (!reader.skip_string())
        return "malformed user_data key in hello message";
      if (!skip_scalar_variant(reader))
        return "user_data value in hello message is not a scalar or is malformed";
    }
    return nullptr;
  }

  bool leading_count_fits(const std::vector<char>& payload, size_t minimum_element_size)
  {
    payload_reader reader(payload);
    uint32_t count = 0;
    return reader.read_unsigned_int(count) && uint64_t(count) * minimum_element_size <= reader.left();
  }

  fc::optional<closing_connection_message> read_closing_connection_message(const std::vector<char>& payload)
  {
    payload_reader reader(payload);
    uint32_t reason_length = 0;
    if (!reader.read_string_length(reason_length))
      return fc::optional<closing_connection_message>();
    const char* reason = reader.next();
    reader.skip(reason_length);
    uint8_t closing_due_to_error = 0;
    if (!reader.read_byte(closing_due_to_error))
      return fc::optional<closing_connection_message>();
    return closing_connection_message(std::string(reason, std::min<size_t>(reason_length, GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH)),
                                      closing_due_to_error != 0);
  }

  size_t p2p_item_hash::operator()(const item_hash_t& hash) const
  {
    return siphash13(hash._hash, sizeof(hash._hash));
  }

  size_t p2p_item_hash::operator()(const item_id& item) const
  {
    unsigned char buffer[sizeof(item.item_type) + sizeof(item.item_hash._hash)];
    std::memcpy(buffer, &item.item_type, sizeof(item.item_type));
    std::memcpy(buffer + sizeof(item.item_type), item.item_hash._hash, sizeof(item.item_hash._hash));
    return siphash13(buffer, sizeof(buffer));
  }

  size_t p2p_endpoint_hash::operator()(const fc::ip::endpoint& endpoint) const
  {
    unsigned char buffer[1 + 16 + sizeof(uint16_t)] = {};
    const fc::ip::address& address = endpoint.get_address();
    size_t length = 1;
    if (address.is_ipv4())
    {
      const uint32_t ipv4 = address.get_ipv4().addr;
      buffer[0] = 4;
      std::memcpy(buffer + length, &ipv4, sizeof(ipv4));
      length += sizeof(ipv4);
    }
    else
    {
      buffer[0] = 6;
      std::memcpy(buffer + length, address.get_ipv6().addr.data, 16);
      length += 16;
    }
    const uint16_t port = endpoint.port();
    std::memcpy(buffer + length, &port, sizeof(port));
    length += sizeof(port);
    return siphash13(buffer, length);
  }

  const core_message_type_enum trx_message::type                             = core_message_type_enum::trx_message_type;
  const core_message_type_enum block_message::type                           = core_message_type_enum::block_message_type;
  const core_message_type_enum compressed_block_message::type                = core_message_type_enum::compressed_block_message_type;
  const core_message_type_enum item_ids_inventory_message::type              = core_message_type_enum::item_ids_inventory_message_type;
  const core_message_type_enum blockchain_item_ids_inventory_message::type   = core_message_type_enum::blockchain_item_ids_inventory_message_type;
  const core_message_type_enum fetch_blockchain_item_ids_message::type       = core_message_type_enum::fetch_blockchain_item_ids_message_type;
  const core_message_type_enum fetch_items_message::type                     = core_message_type_enum::fetch_items_message_type;
  const core_message_type_enum item_not_available_message::type              = core_message_type_enum::item_not_available_message_type;
  const core_message_type_enum item_busy_message::type                       = core_message_type_enum::item_busy_message_type;
  // Legacy message types (IPv4-only wire format)
  const core_message_type_enum legacy_hello_message::type                    = core_message_type_enum::legacy_hello_message_type;
  const core_message_type_enum legacy_connection_rejected_message::type      = core_message_type_enum::legacy_connection_rejected_message_type;
  const core_message_type_enum legacy_address_message::type                  = core_message_type_enum::legacy_address_message_type;
  const core_message_type_enum legacy_check_firewall_message::type           = core_message_type_enum::legacy_check_firewall_message_type;
  const core_message_type_enum legacy_check_firewall_reply_message::type     = core_message_type_enum::legacy_check_firewall_reply_message_type;

  // New message types (IPv6-aware wire format)
  const core_message_type_enum hello_message::type                           = core_message_type_enum::hello_message_type;
  const core_message_type_enum connection_rejected_message::type             = core_message_type_enum::connection_rejected_message_type;
  const core_message_type_enum address_message::type                         = core_message_type_enum::address_message_type;
  const core_message_type_enum check_firewall_message::type                  = core_message_type_enum::check_firewall_message_type;
  const core_message_type_enum check_firewall_reply_message::type            = core_message_type_enum::check_firewall_reply_message_type;

  // Unchanged message types
  const core_message_type_enum connection_accepted_message::type             = core_message_type_enum::connection_accepted_message_type;
  const core_message_type_enum address_request_message::type                 = core_message_type_enum::address_request_message_type;
  const core_message_type_enum closing_connection_message::type              = core_message_type_enum::closing_connection_message_type;
  const core_message_type_enum current_time_request_message::type            = core_message_type_enum::current_time_request_message_type;
  const core_message_type_enum current_time_reply_message::type              = core_message_type_enum::current_time_reply_message_type;
  const core_message_type_enum get_current_connections_request_message::type = core_message_type_enum::get_current_connections_request_message_type;
  const core_message_type_enum get_current_connections_reply_message::type   = core_message_type_enum::get_current_connections_reply_message_type;

  message::message(const block_message& msg)
  {
    assert(msg.full_block);
    FC_ASSERT(msg.full_block, "Can't send a block_message when we don't have the full_block");
    msg_type = block_message::type;
    const hive::chain::uncompressed_block_data& uncompressed_data = msg.full_block->get_uncompressed_block();
    size = uncompressed_data.raw_size + sizeof(block_id_type);
    data.resize(size);
    memcpy(data.data(), uncompressed_data.raw_bytes.get(), uncompressed_data.raw_size);
    memcpy(data.data() + uncompressed_data.raw_size, &msg.full_block->get_block_id(), sizeof(block_id_type));
  }

  block_message message::as_block_message( hive::chain::blockchain_worker_thread_pool& thread_pool ) const
  {
    try {
      FC_ASSERT(msg_type == block_message::type);

      // an old-style block_message was serialized version of the signed_block, followed by the block_id
      // we've changed the block_message to contain a full_block record, but we still need to
      // deserialize the old format from the network.
      // When deserializing it as a full block, we just want to take the bytes from the message and
      // stuff them into the full_block's uncompressed_data field.
      // The block_id part is just a ripemd160 at the end, so we'll lop that off.

      FC_ASSERT(data.size() > sizeof(block_id_type));
      hive::chain::uncompressed_block_data uncompressed_block;
      uncompressed_block = hive::chain::uncompressed_block_data();
      uncompressed_block.raw_size = data.size() - sizeof(block_id_type);
      uncompressed_block.raw_bytes.reset(new char[uncompressed_block.raw_size]);
      memcpy(uncompressed_block.raw_bytes.get(), data.data(), uncompressed_block.raw_size);

      // the remainder of the message is the block_id, but the block_message actually gets this
      // out of the block data itself, so we can just ignore it instead of unpacking it
      // memcpy(&message.block_id, data.data() + uncompressed_block.raw_size, sizeof(block_id_type));

      // begin processing the block in the worker threads
      std::shared_ptr<full_block_type> full_block = full_block_type::create_from_uncompressed_block_data(std::move(uncompressed_block.raw_bytes), uncompressed_block.raw_size);
      thread_pool.enqueue_work(full_block, hive::chain::blockchain_worker_thread_pool::data_source_type::block_received_from_p2p);

      return block_message(full_block);
    } FC_RETHROW_EXCEPTIONS(warn, "error unpacking network message as a block_message");
  }

  namespace
  {
    constexpr size_t COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE = 2;
  }

  message::message(const hive::chain::compressed_block_data& compressed_data)
  {
    msg_type = compressed_block_message::type;

    // we need two extra bytes to specify whether the block is compressed, and if it is, what dictionary
    // to use to decompress it (same data as is stored in the block_log's index)
    data.resize(COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE + compressed_data.compressed_size);
    if (compressed_data.compression_attributes.flags == hive::chain::block_flags::zstd)
      data[0] |= 0x80;
    if (compressed_data.compression_attributes.dictionary_number)
    {
      data[0] |= 0x40;
      data[1] = *compressed_data.compression_attributes.dictionary_number;
    }

    memcpy(&data[COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE], compressed_data.compressed_bytes.get(), compressed_data.compressed_size);
    size = data.size();
  }

  compressed_block_message message::as_compressed_block_message( hive::chain::blockchain_worker_thread_pool& thread_pool ) const
  {
    try {
      FC_ASSERT(msg_type == compressed_block_message::type);

      // a compressed_block_message is serialized as two bytes of compression flags,
      // followed by the raw block of compressed data

      FC_ASSERT(data.size() > COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE);

      // decode the block attributes in the first two bytes
      hive::chain::block_attributes_t block_attributes;
      block_attributes.flags = (data[0] & 0x80) ? hive::chain::block_flags::zstd : hive::chain::block_flags::uncompressed;
      if (data[0] & 0x40)
        block_attributes.dictionary_number = data[1];

      // now decode the size of the data
      const size_t compressed_data_size = data.size() - COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE;
      std::unique_ptr<char[]> compressed_data_bytes(new char[compressed_data_size]);
      memcpy(compressed_data_bytes.get(), &data[COMPRESSED_BLOCK_COMPRESSION_METADATA_SIZE], compressed_data_size);

      // begin processing the block in the worker threads
      std::shared_ptr<full_block_type> full_block = full_block_type::create_from_compressed_block_data(std::move(compressed_data_bytes), 
                                                                                                       compressed_data_size, 
                                                                                                       block_attributes);
      thread_pool.enqueue_work(full_block, hive::chain::blockchain_worker_thread_pool::data_source_type::block_received_from_p2p);

      return compressed_block_message(full_block);
    } FC_RETHROW_EXCEPTIONS(warn, "error unpacking network message as a compressed_block_message");
  }

  message::message(const trx_message& msg)
  {
    assert(msg.full_transaction);
    FC_ASSERT(msg.full_transaction, "Can't send a transaction_message when we don't have the full_transaction");
    msg_type = trx_message::type;
    const hive::chain::serialized_transaction_data& serialized_tranaction = msg.full_transaction->get_serialized_transaction();
    size = serialized_tranaction.signed_transaction_end - serialized_tranaction.begin;
    data.resize(size);
    memcpy(data.data(), serialized_tranaction.begin, size);
  }

  trx_message message::as_trx_message() const
  {
    try {
      FC_ASSERT(msg_type == trx_message::type);

      // not given to the worker threads here: node_impl::process_trx_message() does it once it checked the
      // transaction was asked for and has a shape the node takes
      std::shared_ptr<hive::chain::full_transaction_type> full_transaction = hive::chain::full_transaction_type::create_from_serialized_transaction(data.data(), data.size(), 
                                                                                                                                                    true /* cache this transaction */);
      return trx_message(full_transaction);
    } FC_RETHROW_EXCEPTIONS(warn, "error unpacking network message as a trx_message");
  }

} } // graphene::net

