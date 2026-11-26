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
#include <fc/network/tcp_socket.hpp>
#include <graphene/net/message.hpp>

#include <optional>

namespace graphene { namespace net {

  namespace detail { class message_oriented_connection_impl; }

  class message_oriented_connection;

  /** one message to write without owning its payload: the header, and `header.size` bytes at `payload`
   *  that must stay valid until the write returns */
  struct message_to_write
  {
    message_header header;
    const char* payload = nullptr;
  };

  /** the message the read loop is reading: its header has arrived, and the delegate has not finished handling it */
  struct message_in_progress
  {
    uint32_t msg_type = 0;
    /// the bytes of the message that had arrived when its header was read, the header included
    uint64_t bytes_with_header = 0;
    /// the bytes of the message read so far, header and padding included
    uint64_t bytes_read = 0;
    /// the size of the message on the wire, header and padding included
    uint64_t bytes_total = 0;
    /// when the read that brought the message's header returned
    fc::time_point started;
    /// when a read last brought bytes of the message
    fc::time_point last_progress;
  };

  /** receives incoming messages from a message_oriented_connection object */
  class message_oriented_connection_delegate 
  {
  public:
    virtual void on_message(message_oriented_connection* originating_connection, const message& received_message) = 0;
    virtual void on_connection_closed(message_oriented_connection* originating_connection) = 0;
  };

  /** uses a secure socket to create a connection that reads and writes a stream of `fc::net::message` objects */
  class message_oriented_connection
  {
     public:
       message_oriented_connection(message_oriented_connection_delegate* delegate = nullptr);
       ~message_oriented_connection();
       fc::tcp_socket& get_socket();

       void accept();
       void bind(const fc::ip::endpoint& local_endpoint);
       void connect_to(const fc::ip::endpoint& remote_endpoint);

       void send_message(const message& message_to_send);
       /** pads every message into one buffer and writes it with a single write and flush; the bytes
        *  on the wire are the same as sending each message with send_message() in order */
       void send_messages(const std::vector<message_to_write>& messages_to_send);
       void close_connection();
       void destroy_connection(const char* caller);
       /** lifts the limit on the size of received messages from GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE to
        *  MAX_MESSAGE_SIZE, and grows the buffers from GRAPHENE_NET_HANDSHAKE_BUFFER_SIZE to
        *  GRAPHENE_NET_CONNECTION_BUFFER_SIZE; called once the peer's hello is accepted */
       void allow_full_size_messages();

       uint64_t       get_total_bytes_sent() const;
       uint64_t       get_total_bytes_received() const;
       fc::time_point get_last_message_sent_time() const;
       fc::time_point get_last_message_received_time() const;
       /// when a write last put bytes into the socket, which a write of many bytes does several times before it completes
       fc::time_point get_last_write_progress_time() const;
       /** the message being read, if its header has arrived: while its payload arrives, and while the delegate's
        *  on_message() handles it */
       const std::optional<message_in_progress>& get_message_in_progress() const;
       fc::time_point get_connection_time() const;
       fc::sha512     get_shared_secret() const;
     private:
       std::unique_ptr<detail::message_oriented_connection_impl> my;
  };
  typedef std::shared_ptr<message_oriented_connection> message_oriented_connection_ptr;

} } // graphene::net
