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

/*
 * The p2p layer's limits, grouped by the subsystem that owns them.  libraries/net/README.md lists every one of them
 * (and every node_configuration option) in one table with its unit, owner, derivation and whether it was measured.
 *
 * Each value says what it is based on, in a "Basis:" line:
 *   derived      - computed from other constants here; change those instead
 *   measured     - set from a recorded measurement
 *   reasoned     - argued in its comment, not measured
 *   unvalidated  - a plausible guess nobody has measured or argued from data yet; a candidate for the next live check
 */

// ---------------------------------------------------------------------------------------------------------------------
// Protocol versions and hello capabilities.  Owner: node_impl::on_hello_message(), generate_hello_user_data()
// ---------------------------------------------------------------------------------------------------------------------

#define GRAPHENE_NET_PROTOCOL_VERSION                              107
#define GRAPHENE_NET_PROTOCOL_COMPRESSED_BLOCKS_VERSION            107 // support for compressed blocks added in 107
#define GRAPHENE_NET_PROTOCOL_ADVERTISE_BLOCKS_BY_BLOCK_ID_VERSION 107 // share blocks by block_id instead of by block_message hash added in 107
#define GRAPHENE_NET_PROTOCOL_FIREWALL_CHECK_VERSION               106 // support for the firewall check was added in 106

// the minimum protocol version we accept a connection from.  Version 106 shipped many years ago
// (steem era); every known client since has reported its protocol version, chain id, and last
// known hardfork block, so requiring them costs nothing and closes the loophole where a peer
// reporting none of them silently bypassed every compatibility check
#define GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION                      106

/**
 * The key of the hello's user_data by which a node says it queues the transactions a peer asks for only as its send
 * queue drains (peer_connection::send_transaction_reply()), so a peer may keep several requests outstanding with it
 * (GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER).  Older nodes ignore keys they don't know.
 */
#define GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES        "defers_transaction_replies"

/**
 * The key of the hello's user_data by which a node says it understands item_busy_message: a transaction it asks for
 * that the peer has but won't queue now, because the replies already waiting for its send queue are at their limit
 * (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER), is answered so rather than with item_not_available, which
 * counts as withholding.  Older nodes ignore keys they don't know, and are answered item_not_available as before.
 */
#define GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY             "understands_item_busy"

/**
 * The key of the hello's user_data by which a node says its transaction message cache keeps a transaction for a fixed
 * time (GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_DURATION_SEC), however many blocks pass.  Only such a peer is struck for
 * answering item_not_available for a transaction it advertised that another peer then delivers: a node without the
 * key expires its cache by block count, so a transaction it advertised can leave its cache within seconds, and its
 * answer only demotes it.  Blocks are judged alike from every peer.  Older nodes ignore keys they don't know.
 */
#define GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME        "keeps_transactions_by_time"

/**
 * Define this to enable debugging code in the p2p network interface.
 * This is code that would never be executed in normal operation, but is
 * used for automated testing (creating artificial net splits,
 * tracking where messages came from and when)
 */
#define ENABLE_P2P_DEBUGGING_API                             1

/**
 * 2MiB
 */
#define MAX_MESSAGE_SIZE                                     (1024*1024*2 + 20) //20 for block_type_id size

// ---------------------------------------------------------------------------------------------------------------------
// Connection admission: dialing, handshakes, per-host and per-family shares.
// Owner: node_impl::p2p_network_connect_loop(), accept_loop(), on_hello_message(), select_connection_candidates()
// ---------------------------------------------------------------------------------------------------------------------

#define GRAPHENE_NET_TEST_SEED_IP                            "104.236.44.210" // autogenerated
#define GRAPHENE_NET_TEST_P2P_PORT                           1700
#define GRAPHENE_NET_DEFAULT_P2P_PORT                        1776
#define GRAPHENE_NET_DEFAULT_DESIRED_CONNECTIONS             20
#define GRAPHENE_NET_DEFAULT_MAX_CONNECTIONS                 200
#define GRAPHENE_NET_DEFAULT_PEER_CONNECTION_RETRY_TIME      30 // seconds
/**
 * The peer database holds at most GRAPHENE_NET_MAX_PEERDB_SIZE records, in memory and in peers.json, and the bound holds
 * as each record is stored.  A record is verified while it holds a last_verified_time: an outbound connection of ours
 * to its endpoint completed the hello exchange (a key exchange alone, or a connection the peer opened, does not), it
 * lost it again after GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS failed dials in a row (a connection closed for a
 * failure after its hello counting as one) or GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC without a success; any other
 * is unverified.  A new endpoint past the bound
 * takes the place of the unverified record learned least recently by our own clock (last_learned_time, never the
 * last_seen_time a peer gives), of the verified one verified least recently where GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS
 * calls for it.  An endpoint we hold a connection to or the operator configured (seed, add-node) is never evicted,
 * and a new one takes the place of any record the guard doesn't keep; with no place a newcomer is not stored
 * (peer_database::update_entry()).
 * Basis: inherited (the bound releases load peers.json to).
 */
#define GRAPHENE_NET_MAX_PEERDB_SIZE                           1000
/**
 * Places of the peer database that verified records don't take from unverified ones: a new unverified endpoint takes
 * the place of a verified record while fewer unverified ones are held, and a new verified one takes the place of an
 * unverified record only while more are held.  So new addresses are learned however many records are verified.
 * Basis: reasoned (a quarter of the database).
 */
#define GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS          (GRAPHENE_NET_MAX_PEERDB_SIZE / 4)
/**
 * Dials of ours to a verified record's endpoint that fail in a row (refused, timed out, rejected or closed before the
 * hello exchange completed) before the record counts as unverified again.  The connect loop's backoff makes this
 * about half an hour of failures at the default peer_connection_retry_timeout.
 * Basis: reasoned (longer than a node's restart for an upgrade).
 */
#define GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS          10
/**
 * How long a record stays verified after an outbound connection to its endpoint last completed the hello exchange,
 * was last refreshed while active (GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC) or last closed without a failure
 * after its hello; it counts as unverified from then on, until such a connection again.
 * Basis: reasoned (two weeks: a node offline for a while keeps its verified peers, an endpoint gone for good loses it).
 */
#define GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC              (14 * 24 * 60 * 60)
/**
 * The default of verified_peer_refresh_interval (node_configuration): how long an active outbound connection is held,
 * and its record's time verified grows old, before that is set again and its failed dials cleared (peer_database's
 * record_verified_connection(), which nothing else calls): a connection held for longer than
 * GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC keeps its record verified.  Checked every
 * GRAPHENE_NET_FETCH_UPDATED_PEER_LISTS_INTERVAL_MINUTES.
 * Basis: reasoned (an hour: well below the lifetime, and a connection that worked that long counts as one that works).
 */
#define GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC      (60 * 60)
/**
 * Of the unverified records, at most GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE have a source in one group: an IPv4 /24
 * (an IPv4-mapped IPv6 address counts as the IPv4 address it maps) or an IPv6 /GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH,
 * the source being the address of the peer that gave us the endpoint in an address message, or that connected to us
 * from it, exempt from the per-host limit by host_limit_exempt_subnets or not.  A new one past the share takes the
 * place of the group's record learned least recently.  Only the endpoints the operator configured (seeds, add-node),
 * those a connection of ours to such an endpoint gives us, and those we came to know ourselves have no source and no
 * share.  An endpoint given again refreshes its time learned only when a peer outside
 * the network (GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK) of the source it was first stored from gives it, so
 * neither a group nor the groups of one network can keep their records the freshest.
 * Basis: reasoned (a peer's address message lists its active connections, a few dozen in normal operation).
 */
#define GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE             100
/**
 * Of the unverified records, at most GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK have a source in one wider
 * network: an IPv4 /16 or an IPv6 /GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH, however many groups of
 * GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE it holds.  A new one past it takes the place of the network's record
 * learned least recently.
 * Basis: reasoned (a fifth of the database: one provider's block holds no more).
 */
#define GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK     200
/**
 * The prefix length of the IPv6 network GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK counts as one, as a /16 is
 * for IPv4: the block a regional registry gives one provider.  A multiple of 8.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH         32
#define GRAPHENE_NET_FETCH_UPDATED_PEER_LISTS_INTERVAL_MINUTES 15
#define GRAPHENE_NET_FIREWALL_CHECK_MESSAGE_INTERVAL_MINUTES   5
/**
 * A peer may ask us to dial a node to check whether it accepts connections.  We do one such dial at a time for each
 * peer asking, at most GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS at a time in all; a request over that is answered
 * unable_to_check.  A dial is closed once its key exchange is done, or GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC
 * after it started if that isn't done by then, and answered unable_to_connect.  Such dials are no connection of ours:
 * they count toward no connection limit and leave no peer record.
 * Basis: reasoned (a node asks once per GRAPHENE_NET_FIREWALL_CHECK_MESSAGE_INTERVAL_MINUTES; a key exchange with a
 * reachable node takes a few round trips).
 */
#define GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS                  4
#define GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC           3
/**
 * An endpoint a peer that checked us names is announced as ours once GRAPHENE_NET_OWN_ENDPOINT_REPORTS_REQUIRED
 * peers named it, among the latest answers of GRAPHENE_NET_MAX_OWN_ENDPOINT_REPORTS peers (one counted per peer),
 * unless it is at a local address of one of our connections, which needs no other peer.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_OWN_ENDPOINT_REPORTS_REQUIRED             2
#define GRAPHENE_NET_MAX_OWN_ENDPOINT_REPORTS                  8
#define GRAPHENE_NET_PORT_WAIT_DELAY_SECONDS                   5

/**
 * The error kept in a peer record (last_error) and as a connection's closing reason holds the text of its messages cut
 * to GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH bytes, and its name, what() and log context strings cut to
 * GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH bytes each (bounded_peer_error()).  The reason a peer gives in a
 * connection_rejected_message is cut to GRAPHENE_NET_MAXIMUM_REJECTION_REASON_LENGTH before it is logged or recorded.
 * Basis: reasoned (a closing or rejection reason with the sentence around it; file and method names are short).
 */
#define GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH            1024
#define GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH           128
#define GRAPHENE_NET_MAXIMUM_REJECTION_REASON_LENGTH           GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH
/**
 * The most bytes the peers.json this build writes takes.  A record written by this build takes about 8 KB when every
 * byte of its error's text and what() is escaped in JSON (measured: 7.7 KB), under 16 KB with every string of the error
 * at its limit.
 * Basis: derived (GRAPHENE_NET_MAX_PEERDB_SIZE records of 16 KB).
 */
#define GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE                  (GRAPHENE_NET_MAX_PEERDB_SIZE * 16 * 1024)
/**
 * A peers.json larger than this is not parsed: the node starts with an empty peer database and says so.  A smaller one
 * holding more than GRAPHENE_NET_MAX_PEERDB_SIZE records, as an older build may have written, is loaded down
 * to the bound (peer_database::open()).  Parsing takes a few times the file's size in memory, once at start.
 * Basis: reasoned (four times what this build writes, tens of thousands of records as older builds write them).
 */
#define GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE             (4 * GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE)
/**
 * Of an address message, at most GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE addresses are taken, and at most
 * GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE from one connection in a minute; the others are ignored, and the
 * connection is kept.  Released nodes (1.28.x) answer an address request with their active connections, at most
 * their maximum_number_of_connections (200 by default), and never more than their peer database holds
 * (GRAPHENE_NET_MAX_PEERDB_SIZE); we ask once at the handshake and then every
 * GRAPHENE_NET_FETCH_UPDATED_PEER_LISTS_INTERVAL_MINUTES.
 * Basis: derived (a full peer database per message, two such messages a minute).
 */
#define GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE                 GRAPHENE_NET_MAX_PEERDB_SIZE
#define GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE         (2 * GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE)

/**
 * The connect loop runs again when it is triggered (a peer was added or learned, a connection closed or
 * failed), but at most once per GRAPHENE_NET_CONNECT_LOOP_MINIMUM_INTERVAL_MS: a peer that accepts the
 * handshake and drops us is due again at once and triggers the loop each time, so the interval bounds how
 * often such a peer is redialed (one whose address pair is still held by our previous connection waits
 * GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC, then GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC).
 * Without a trigger it runs again GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC after an iteration, for
 * state changes that do not trigger it (a peer's retry delay expiring).
 * Basis: reasoned.
 */
#define GRAPHENE_NET_CONNECT_LOOP_MINIMUM_INTERVAL_MS        1000
#define GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC           10

// how long the connect loop trusts a route-lookup result for a peer address before probing
// again, so that interface/route changes (link coming up, a default route appearing) are
// picked up without re-probing every candidate on every pass
#define GRAPHENE_NET_ROUTE_PROBE_CACHE_SEC                         60

/// node_configuration::peer_inactivity_timeout's default: a handshaking connection that exchanged no message for this long is closed
#define GRAPHENE_NET_PEER_HANDSHAKE_INACTIVITY_TIMEOUT       5

/**
 * A connection still handshaking (key exchange, hellos, address exchange) this many seconds after it was accepted
 * or dialed is closed, whatever it sends meanwhile: the inactivity timeout above counts any message as activity, and
 * a peer may send time and address requests before its hello.  An honest handshake takes a few round trips.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC                  15
/**
 * An inbound connection whose key exchange hasn't completed this many seconds after it was accepted is closed: a peer
 * sends its key as soon as it is connected, so this needn't wait for the inactivity timeout above.  The check runs
 * once a second, so such a connection is closed 1 to 2 s after it was accepted.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC                1
/**
 * How many inbound connections whose hello we haven't accepted the node holds at once, counting those it is closing
 * until their socket is closed, those from an address exempt from the per-host limit (node_configuration::
 * host_limit_exempt_subnets) too.  Such connections hold no connection slot (they don't
 * count toward the desired or maximum number of connections), so peers that never send a hello can't keep the node
 * from dialing or from accepting hellos.  A connection accepted past the limit closes the oldest held one that has
 * sent no hello, from the network group (connection_network_group_of()) most of those come from; one is refused only
 * when every held one has sent its hello (select_handshaking_connection_to_close()).
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS 32
/**
 * How many of those may come from one address at once (an IPv4 address, or the
 * GRAPHENE_NET_IPV6_HANDSHAKING_HOST_PREFIX_LENGTH prefix of an IPv6 one, see
 * exceeds_handshaking_connections_per_host()), unless it is exempt from the per-host limit or the limit is 0; one past
 * it is closed at accept, before the node-wide limit closes anything for it.  A host (connection_host_of()) that
 * already holds as many connections whose hello we accepted as a hard per-host limit allows
 * (node_configuration::relax_per_host_limit false) may have one, to be told so in the rejection of its hello.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST 2
/**
 * The prefix length of the IPv6 block that counts as one address for GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST:
 * the /64 one machine is given, not the /48 of the per-host limit, so that nodes of different customers of a provider
 * /48 dialing us at once, after a restart say, are not closed at accept.  A multiple of 8.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_IPV6_HANDSHAKING_HOST_PREFIX_LENGTH     64
/**
 * How often, at most, a node closing inbound connections at accept, or handshaking ones to take on new ones (see above),
 * warns that it does, with their count
 */
#define GRAPHENE_NET_REFUSED_HANDSHAKE_WARNING_INTERVAL_SEC  60
/**
 * How long the accept loop waits after accepting a connection failed (out of file descriptors, say) before it tries
 * again, so that a failure that persists doesn't keep the node's thread busy
 * Basis: reasoned.
 */
#define GRAPHENE_NET_ACCEPT_FAILURE_PAUSE_MS                 100
/// How often, at most, the accept loop logs that accepting failed, with how many times it did since it last logged
#define GRAPHENE_NET_ACCEPT_FAILURE_LOG_INTERVAL_SEC         60
/**
 * Until we accept a peer's hello, a message it announces as larger than this ends the connection before anything is
 * allocated for it.  The messages allowed before a hello are small; an address message is the largest, about 70 bytes
 * an address.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE          (64 * 1024)
/**
 * A hello or legacy hello larger than this is rejected (invalid_hello_message) before it is decoded.  The hellos
 * nodes send are 630 to 680 bytes, with 10 to 12 user_data entries.
 * Basis: reasoned (over ten times a real hello).
 */
#define GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE              (8 * 1024)
/**
 * A hello whose user_data has more entries than this is rejected before it is decoded, and so is one whose
 * user_data holds anything but scalar values (null, numbers, bools, strings) or whose strings declare more bytes
 * than follow (find_hello_payload_problem()).  Decoding a variant object takes time quadratic in its entries.
 * Basis: reasoned (over five times the entries of a real hello).
 */
#define GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES         64
/**
 * How much of the reason a peer gives in its closing_connection_message is kept and logged; the rest is skipped
 * unread, and so is the exception that follows its error flag (read_closing_connection_message()).
 * Basis: reasoned (the reasons nodes give are a sentence).
 */
#define GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH           512
/**
 * The size of a connection's read buffer and of the stcp_socket read and write buffers until we accept the peer's
 * hello (GRAPHENE_NET_CONNECTION_BUFFER_SIZE after that), so a connection that never gets there costs little memory.
 * Basis: measured (heap per handshaking connection about 62 KB against 211-232 KB with the full buffers).
 */
#define GRAPHENE_NET_HANDSHAKE_BUFFER_SIZE                   (2 * 1024)
/**
 * The size of those buffers once we have accepted the peer's hello: each read takes whatever the kernel holds, up to
 * this much, so a busy connection is read in few reads.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_CONNECTION_BUFFER_SIZE                  (64 * 1024)
/**
 * How long, at most, a connection's read loop waits for the task it posts when it lets the other tasks of the p2p
 * thread run (every 256 messages handled in a row).  fc runs tasks in the order they were posted, whatever priority
 * they ask for, so that task runs once the tasks ready before it did, and those posted after it don't hold the loop.
 * The task asks for the lowest priority: should that be applied, it would run only once no other task is ready, and
 * the wait ends after this long instead, the loop then going on in its turn.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_READ_LOOP_YIELD_MAX_WAIT_MS             10

/**
 * The prefix length of the IPv6 block that counts as one host (connection_host_of()).  Providers give one customer a
 * /48 as often as a /64, so a /48 is one host: different operators inside one provider /48 share its per-host limit
 * and, while it is relaxed, come in under the relaxed rule.  A multiple of 8.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH                 48
/**
 * node_configuration::maximum_connections_per_host's default: how many connections, at most, are held to one host
 * (an IPv4 address or an IPv6 /48).  Several nodes run on one machine have node ids of their own, so without it a
 * host offering many ports can take most of the connection slots.  0 for no limit.  Addresses in
 * node_configuration::host_limit_exempt_subnets (loopback by default) are never limited, and neither are seed and
 * add-node targets.  Whether the limit gives way while candidates on other hosts can't fill the desired connections
 * is node_configuration::relax_per_host_limit.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_DEFAULT_MAX_CONNECTIONS_PER_HOST        2
/**
 * The share, in percent of the desired connections, that the connect loop reserves for each address family while
 * that family has candidates to dial, counting the outbound connections held only; the rest go to the candidates of
 * either family in the peer database's order.  At most 50.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_DEFAULT_RESERVED_ADDRESS_FAMILY_PERCENT 25
/**
 * How many outbound connections the connect loop holds to one network group (connection_network_group_of(): an IPv4
 * /16 or an IPv6 /32) while candidates in other groups can take a slot; only when none can does a group get more, the
 * group holding the fewest first.  So the slots spread over providers, not only over hosts.  Addresses exempt from
 * the per-host limit, loopback, and seed and add-node targets are outside it, and so is every address when
 * maximum_connections_per_host is 0.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAXIMUM_OUTBOUND_CONNECTIONS_PER_GROUP  2
/**
 * The share, in percent of maximum_number_of_connections (rounded up), of the inbound connections whose hello we
 * accepted that one network group may hold for a hello from a peer dialing us to be accepted; past it the hello is
 * rejected with too_many_connections_from_host, and an inbound connection from a group at it is closed at accept.  The
 * connections we dialed don't count against it.  With the default 200 connections that is 50 per group: a node then
 * needs peers from at least four groups to fill its slots, and the honest peers of one hosting provider block only
 * reach it on a node that accepts over 50 of them, more than the connections most nodes hold altogether (20 dialed
 * plus those dialing in).  While node_configuration::relax_per_host_limit is set, the share gives way when the
 * connections held and the peer database's candidates span fewer groups than it takes to fill the slots under it (a
 * testnet or private network in one /16): a group may then hold maximum_number_of_connections divided by the groups
 * there are, rounded up (get_relaxed_connections_per_group()).  The same exemptions as above.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAXIMUM_GROUP_SHARE_PERCENT             25
/**
 * How long the connect loop leaves a peer alone after dialing it failed because our previous connection to it still
 * holds the local and remote address/port pair, once GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES dials after
 * GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC found it still in use: the time a closed TCP connection lingers in
 * TIME_WAIT on Linux.  The peer's record counts no failure for it.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC         60
/**
 * How long the connect loop leaves such a peer alone after each of the first
 * GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES dials in a row that found the address pair in use.  The pair is
 * often held only while our own connection to the peer is still being torn down (the peer is redialed as soon as it
 * closes), and on loopback Linux's default tcp_tw_reuse lets a new outgoing connection take a TIME_WAIT pair after 1 s.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC   2
#define GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES     3
/**
 * How often, at most, a node refusing hellos for the per-host limit warns that most of its inbound connections come
 * from the refused peer's host, which is what a proxy rewriting source addresses looks like.
 */
#define GRAPHENE_NET_SHARED_INBOUND_HOST_WARNING_INTERVAL_SEC 600

/**
 * How often, at most, a node refusing a hello that carries its own key with another node id warns that the two nodes
 * share a key.
 */
#define GRAPHENE_NET_SHARED_NODE_KEY_WARNING_INTERVAL_SEC 600
/**
 * How often, at most, a node says that it let connections past a relaxed per-host limit, which it does while no
 * candidates on other hosts fill its desired connections.
 */
#define GRAPHENE_NET_HOST_LIMIT_RELAXED_LOG_INTERVAL_SEC     600
/**
 * Default node_configuration::host_limit_relax_delay: for how many seconds after the node starts a relaxed per-host
 * limit stays hard.  Right after a restart the connect loop knows few hosts, and relaxing at once would let the first
 * host it reaches take most of the slots before peer exchange names others.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_DEFAULT_HOST_LIMIT_RELAX_DELAY_SEC      60
/**
 * How many of the candidates the per-host limit left out the connect loop considers per pass while the limit is
 * relaxed (the first ones, in the peer database's order: most recently seen first).  Each relaxed step looks at each
 * of them, so this bounds a pass however many candidates one host offers.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS         64
/**
 * How many failed attempts a rejection with too_many_connections_from_host counts toward a peer's retry backoff at
 * most: such a rejection says the peer's host is full now, maybe because another node shares our address (a NAT or
 * a shared /48), not that the peer is gone, so the redial delay stops growing at (this + 1) * peer_connection_retry_timeout.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_HOST_LIMIT_REJECTIONS_COUNTED       2

// how far a peer's head may lag behind the oldest block we still have (our tail block, above 1
// only when we prune our block log) and still be treated as a peer we can serve.  A node that
// keeps no block log (block-log-split = 0) has its last irreversible block as the tail, and with
// one-block irreversibility that is its head block or close to it, so peers in live sync are
// often momentarily behind it; they get the missing blocks through normal block propagation.
// Peers further behind are rejected at the handshake or disconnected with an explanation,
// instead of being sent block ids we don't have
#define GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS                      20

// ---------------------------------------------------------------------------------------------------------------------
// Send queue and the transaction budget.  Owner: peer_connection (send_queueable_message(), send_transaction_reply(),
// send_transaction_inventory(), send_queued_messages_task())
//
// A peer's send queue holds at most GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES; a message that would take it over
// closes the connection.  The one exception is a single message outside the limit, one at a time, whatever else is
// queued: one larger than the limit, or a transaction reply larger than the transaction budget.  A transaction may be
// as large as the head block allows (the voted maximum_block_size - 256, so at most HIVE_MAX_BLOCK_SIZE - 256), over the
// limit.  What is queued with it, while it waits or is written, is held to the limit without it, and a second such
// message while it is queued or written closes the connection.  Every queued message counts
// GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES beside its body, so a message with an empty body is not free and the queue
// holds at most GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES / GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES messages.
// A queued block counts only the few bytes of its placeholder (peer_connection::virtual_queued_block_message): it is
// looked up and built only when it nears the front of the queue (GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD), so blocks
// never use the queue's bytes, and need no share of them.  What does count is transaction traffic and the other
// messages built when queued (sync item id inventories, address lists, requests).  Transaction traffic is kept to
// GRAPHENE_NET_TRANSACTION_BUDGET_BYTES of the queue: what goes past it waits outside the queue and is queued as the
// queue drains, a reply larger than the budget once the place outside the limit is free; inventory waits while any
// reply does, except fast-confirms', which may take GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES.  The
// other half is headroom for the other messages, for fast-confirm inventory past the budget, for the one transaction a
// reply or inventory may queue past the budget, and for an older peer that queues its whole reply at once.
//
// What one connection holds toward a peer that reads slowly or not at all, beside its read side:
//  - counted against GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES: the queued messages, each its body (a transaction
//    reply its serialized size, though shared) and GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES;
//  - the one message outside that limit, up to HIVE_MAX_BLOCK_SIZE - 256 for a transaction (its shared serialization);
//  - the batch being written: messages up to GRAPHENE_NET_MAXIMUM_BATCHED_SEND_BYTES and the one that crosses it.  A
//    transaction is written from its shared serialization, the others from a message built when queued, or at send time
//    for a block (a copy of its, possibly compressed, serialization);
//  - the socket's one GRAPHENE_NET_CONNECTION_BUFFER_SIZE write buffer, which stages every batch rather than a private
//    copy of it;
//  - transaction ids waiting to be advertised: at most GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER, 20
//    bytes each;
//  - requested transactions waiting for the queue: at most GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER of
//    serialized transactions and GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER shared pointers.  They are shared
//    with the transaction cache, but keep their transactions alive after the cache evicts them;
//  - the blocks looked up ahead (GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD), each up to HIVE_MAX_BLOCK_SIZE, shared
//    with the block cache, but kept alive, with the compressed form made for the peer, until written.
// The queued messages other than transactions, the messages built for the batch, the buffer and the waiting ids are the
// connection's own memory; the transactions (queued, outside the limit or waiting) and the blocks looked up ahead are
// shared memory that a slow reader keeps alive.
// ---------------------------------------------------------------------------------------------------------------------

/// Basis: reasoned (inherited from graphene).
#define GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES        (1024 * 1024)

/**
 * What each message in a peer's send queue counts against GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES (and in the
 * queue's size everywhere it is compared) beside its body (queued_message::get_size_in_queue()): the queued_message
 * object, its heap block and its slot in the queue.  peer_connection.cpp checks that it covers each kind of queued message.
 * Basis: measured (about 85 bytes a message on x86-64), rounded up.
 */
#define GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES           128

/**
 * The one transaction byte budget the node and its peers' send queues agree on.  The four 512 KiB limits are this
 * value, so they can't drift apart:
 *  - GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES: replies we queue for a peer (sender side)
 *  - GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES: inventory we queue for a peer (sender side)
 *  - GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH: what one of our requests may expect back (requester side)
 *  - GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER: what all our requests to a peer may expect back (requester side)
 * The requester-side limits equal the sender-side reply budget so that a full request, or our whole window, fits in
 * the part of a peer's queue its replies may use.
 * Basis: derived (half of GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES).
 */
#define GRAPHENE_NET_TRANSACTION_BUDGET_BYTES                (GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES / 2)

/**
 * The transactions a peer asks for are queued for it only while its send queue, not counting its one message outside
 * GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, holds at most this many bytes with them; one larger than this takes
 * that place outside the limit once it is free (a transaction may be as large as the voted maximum_block_size - 256
 * bytes, up to HIVE_MAX_BLOCK_SIZE - 256).  The rest of the reply waits outside the queue and is queued, in order, as the queue
 * drains, and transaction inventory other than fast-confirms' isn't queued while any of it waits.
 * Basis: derived (GRAPHENE_NET_TRANSACTION_BUDGET_BYTES).
 */
#define GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES  GRAPHENE_NET_TRANSACTION_BUDGET_BYTES
/**
 * A fast-confirm's inventory we advertise to a peer (peer_connection::send_fast_confirm_inventory()) is queued, ahead of
 * the queued transaction traffic, only while the peer's send queue, not counting its one message outside
 * GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, holds at most this many bytes with it; otherwise it waits as other
 * inventory does.  It is queued while replies wait too, which the rest of the inventory is not, as a fast-confirm
 * that waits for them may no longer help its block: so it gets the room the replies may fill, and 16 KiB more, enough
 * for about a hundred inventories of one id while the witnesses broadcast seven fast-confirms a second.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES (GRAPHENE_NET_TRANSACTION_BUDGET_BYTES + 16 * 1024)
/**
 * A transaction inventory we advertise to a peer is queued only if the peer's send queue holds at most this many
 * bytes with it; otherwise its ids wait outside the queue and are queued, newest first, as the queue drains (see
 * GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER).  Inventories are queued for every peer as fast as
 * transactions arrive, whatever the peer reads, so a burst of new transactions toward a slow reader would otherwise
 * take its queue over GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES and close the connection.  The budget is the one
 * replies get, so inventory and replies together stay within it.
 * Basis: derived (GRAPHENE_NET_TRANSACTION_BUDGET_BYTES).
 */
#define GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES GRAPHENE_NET_TRANSACTION_BUDGET_BYTES
/**
 * The most transaction ids one inventory message we advertise carries: a quarter of
 * GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES, so a queue holding other traffic still has room for one
 * and the next can be queued before the previous one has been written out.
 * Basis: derived (20 bytes an id).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_IDS_PER_MESSAGE (GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES / 4 / 20)
/**
 * How many transaction ids to advertise may wait, per peer, for its send queue to drain below
 * GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES: as many as that budget holds.  Past it the oldest are
 * dropped, and the peer learns of those transactions from another peer or from a block.  Stale ids are dropped
 * sooner (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS).
 * Basis: derived (20 bytes an id).
 */
#define GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER (GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES / 20)
/**
 * How long, at most, a transaction id to advertise waits for the peer's send queue to drain
 * (GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES) before it is dropped as stale: two block intervals.  By
 * then the transaction is probably in a block or the peer has it from another peer, and a fast-confirm that late
 * no longer helps its block become irreversible sooner.
 * Basis: reasoned (two 3 s block intervals).
 */
#define GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS 6000
/**
 * How often (at most) we log, per peer, the transaction ids to advertise that were dropped because too many waited
 * for its send queue (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER) or they had waited too long
 * (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS) or were no longer cached
 */
#define GRAPHENE_NET_DROPPED_TRANSACTION_INVENTORY_REPORT_INTERVAL_SEC 10
/**
 * How many requested transactions may wait for room in one peer's send queue
 * (see GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES); a peer asking for more than that while they wait
 * is told the rest are not available (or that we are busy, item_busy_message).  Twice what we ourselves keep
 * outstanding with a peer (GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER), so a peer requesting as we do never
 * gets there.
 * Basis: derived (2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER).
 */
#define GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER (2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)
/**
 * How many bytes of requested transactions may wait for room in one peer's send queue, as
 * GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER bounds their count: past it, further transactions the peer
 * asks for are not available.  Our own full item window after a jump to 8 KB transactions (6.4 MB) still waits in
 * full, while a peer that stops reading holds this much at most rather than its count of the largest transactions.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER (8 * 1024 * 1024)
/**
 * The largest transaction we cache for relay and advertise: a larger one could never be sent, as a peer reads no
 * message larger than MAX_MESSAGE_SIZE and we queue no reply larger than
 * GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER.  A transaction from a peer came in one message, so it is
 * within this; one the client broadcasts (from the API) need not be, and is kept by the client but not relayed.
 * Basis: derived (the smaller of MAX_MESSAGE_SIZE and GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER).
 */
#define GRAPHENE_NET_MAX_RELAYED_TRANSACTION_SIZE \
  (MAX_MESSAGE_SIZE < GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER ? MAX_MESSAGE_SIZE \
                                                                                : GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER)
/**
 * A block a peer asks for is queued for sending as its id, and looked up only once it is one of
 * this many messages at the front of the peer's send queue: the lookups (and the compression the
 * worker threads may do for that peer) run ahead of the message being sent, while the blocks held
 * for one peer stay this few however many it asks for.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD           4

/**
 * A peer's queued messages are written to its socket together until the batch reaches this many
 * bytes; the message that crosses the bound is still part of the batch.
 * Basis: reasoned (the size of one connection buffer).
 */
#define GRAPHENE_NET_MAXIMUM_BATCHED_SEND_BYTES              (64 * 1024)

// ---------------------------------------------------------------------------------------------------------------------
// Transaction fetching: per-peer windows, the node-wide gate and its minimum, advertised inventory.
// Owner: node_impl::fetch_items_loop() (transaction_fetch_gate, fetch_minimum_schedule, fetch_turn_order,
// transaction_size_estimate), node_impl::on_item_ids_inventory_message()
// ---------------------------------------------------------------------------------------------------------------------

/**
 * During normal operation, how many transactions one request will fetch
 * from a peer (GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER bounds all
 * those outstanding with it).  This will only come into play when the network
 * is being flooded -- typically transactions will be fetched as soon
 * as we find out about them, so only one item will be requested
 * at a time.  GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH lowers it for
 * a peer sending large transactions.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_TRANSACTIONS_PER_PEER_DURING_NORMAL_OPERATION  400

/**
 * How many transactions may be outstanding with one peer during normal operation, over all the requests
 * in flight with it.  The next request may go out before earlier replies have fully arrived, so a
 * high-latency link carries up to this many transactions per round trip rather than one request's worth.
 * It also bounds what a stalled peer holds back until its requests time out or it disconnects.
 * Basis: derived (two requests).
 */
#define GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER  (2 * GRAPHENE_NET_MAX_TRANSACTIONS_PER_PEER_DURING_NORMAL_OPERATION)

/**
 * How many transactions one peer may have submitted for validation and not yet judged, together with those requested
 * from it and not received yet.  A peer at it is asked for no more transactions (it is kept, and its blocks are
 * fetched as always) until validation results bring it below.  The node-wide maximum_transactions_in_flight
 * (p2p-max-transactions-in-flight, default 10000) bounds the same count over all peers; this bounds the share of it
 * one peer takes, so that one delivering faster than validation keeps up cannot fill it alone.  Twice the item window,
 * so a peer whose earlier deliveries wait for validation can still be asked for a full window.
 * Basis: derived (2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER).
 */
#define GRAPHENE_NET_MAX_UNJUDGED_TRANSACTIONS_PER_PEER  (2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)

/**
 * How many bytes of transactions we expect all the requests outstanding with one peer to bring back, at
 * most, unless one full request (see GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH) expects more.  The
 * expectation is the peer's mean transaction size, which learns of larger transactions only as their replies
 * arrive, so the peer may owe us several times this after a jump in transaction size.  The peer does not drop
 * us for it: it queues our replies only up to GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES and the rest
 * as its queue drains (older peers drop us when their queue passes GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES,
 * which no window based on the mean can rule out).  So this only bounds what a slow or stalled peer holds back;
 * it lets a mix of transactions of a few hundred bytes fill the whole item window
 * (GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER), two full requests per round trip.
 * Applies only to a peer that says in its hello that it defers replies so (GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES):
 * an older peer keeps no more than one full request outstanding, as before pipelining, so a jump in transaction size
 * takes its queue over the limit no sooner than it did then.
 * Basis: derived (GRAPHENE_NET_TRANSACTION_BUDGET_BYTES).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER  GRAPHENE_NET_TRANSACTION_BUDGET_BYTES

/**
 * How many bytes of transactions we expect a single transaction request to bring back, at most.
 * An older peer queues its whole reply at once and drops us when its queue passes
 * GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, so this leaves it room for other traffic and for
 * transactions larger than the peer's recent mean.
 * Basis: derived (GRAPHENE_NET_TRANSACTION_BUDGET_BYTES).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH         GRAPHENE_NET_TRANSACTION_BUDGET_BYTES

/**
 * The transaction size assumed for a peer that has not sent us a transaction yet: a starting guess, not a
 * bound.  A transaction may be as large as the head block allows (maximum_block_size - 256), so a first request
 * sized by this guess can bring back more than GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH; the peer's measured
 * mean takes over as its transactions arrive.  Assuming the largest possible transaction instead would make the
 * first request to a new peer ask for a single transaction.
 * Basis: unvalidated (the value it had while it was defined as HIVE_MAX_TRANSACTION_SIZE).
 */
#define GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE       (64 * 1024)

/**
 * While the pending pool holds more than its gate threshold (graphene::net::is_transaction_fetching_gated();
 * p2p-transaction-fetch-gate-threshold, 0 and so no gate by default) the node requests no transactions, and checks again this often whether the pool has drained below that while
 * transactions wait to be fetched.  The pool drains when a block is applied, so a fraction of the block interval
 * is enough.  Meanwhile arriving inventory and replies wake the fetch loop no more often than this either (blocks
 * still wake it at once), since only the gate's minimum (GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH) could be requested.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS  100

/**
 * However many transactions the transaction fetch gate withholds (closed, or bounded by its headroom;
 * graphene::net::transaction_fetch_gate), a fetch pass still requests this many in all, from the peers in turn
 * (graphene::net::fetch_turn_order), so relay never stops: small and privileged transactions such as fast-confirms
 * (witness_block_approve) can't be told from the rest before they are fetched.  A pass may do so only once per
 * GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS (graphene::net::fetch_minimum_schedule), so a gated node's intake is
 * at most 200 transactions a second, in requests of several transactions, however often replies and inventory wake
 * the fetch loop.  The minimum takes each peer's newest candidates first (graphene::net::fetch_candidate_order): a
 * fast-confirm is broadcast as soon as its block arrives, so it is among the newest ids its relays advertised, while
 * a flood's backlog is older.
 * Basis: unvalidated.
 */
#define GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH  20

/**
 * Of the transaction fetch gate's minimum (GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH), how many transactions one
 * pass may request in all from peers none of whose deliveries the chain has accepted yet, while a peer whose
 * deliveries it accepted still has candidates; the turns of a pass that has only the minimum to give go to the latter
 * first, ranked by how many of their deliveries it accepted (graphene::net::fetch_turn_order).  So peers that only advertise can't outnumber those that
 * deliver, while a new peer still gets turns and so a chance to deliver.  When no such peer has candidates left, the
 * others may take the rest of the minimum.
 * Basis: unvalidated (a quarter of the minimum).
 */
#define GRAPHENE_NET_GATED_FETCH_TRANSACTIONS_FOR_NEW_PEERS  5

/**
 * Within the transaction fetch gate's headroom, one peer is asked for another transaction only while the bytes
 * expected of the transactions outstanding with it are below this percentage of the gate threshold
 * (graphene::net::transaction_fetch_gate::peer_share()), so a few peers can't hold the headroom the others need.  A
 * peer with nothing outstanding can always be asked for one, and the gate's minimum is not bounded by it.
 * Basis: unvalidated (at the threshold libraries/net/README.md suggests for 64 KiB blocks, about 2 MiB, it is about
 * one peer's byte window, GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER, so it binds for smaller thresholds
 * and for peers that hold their requests).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_FETCH_HEADROOM_PERCENT_PER_PEER  25

/**
 * While the transaction fetch gate withholds transactions (closed or bounded by its headroom), how often (at most)
 * the node warns that items to fetch expired, with their sum since the last warning
 * (graphene::net::fetch_expiry_warning_limiter)
 */
#define GRAPHENE_NET_GATED_FETCH_EXPIRY_WARNING_INTERVAL_SEC  30

/* recently lowered from 2 minutes -> 1 minute, to match the cache
 * duration/default wallet expiration time */
#define GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES           1

/// Basis: reasoned (inherited from graphene).
#define GRAPHENE_NET_MAX_TRX_PER_SECOND                      1000

/**
 * How many transactions one peer may have advertised to us within the inventory window
 * (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES) before further advertisements wait or are dropped.  An item_ids_inventory
 * message carrying more ids than this is no advertisement a peer could make, and its sender is disconnected.
 * Basis: derived (the window times GRAPHENE_NET_MAX_TRX_PER_SECOND).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER      (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * GRAPHENE_NET_MAX_TRX_PER_SECOND * 60)
#define GRAPHENE_NET_MAX_ITEM_IDS_PER_INVENTORY_MESSAGE      GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER

/**
 * How long, at most, the inventory record of a transaction the client holds (transaction_inventory::hold()) outlives
 * the inventory window, if the client neither releases it nor reports it gone from its held transactions before.
 * Basis: reasoned (well above the hold of a transaction released as blocks drain a backlog of many blocks ahead of it,
 * and far below the hour a transaction may take to expire, which would otherwise bound the records by intake times that
 * hour).
 */
#define GRAPHENE_NET_MAX_TRANSACTION_HOLD_SEC                600

/**
 * The most transactions one fetch_items message may ask for: twice what we ourselves keep outstanding with a peer
 * (GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER).  A peer asking for more is disconnected.
 * Basis: derived.
 */
#define GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST      (2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)

/**
 * How often (at most) we log, per peer, that advertisements were deferred or
 * dropped because the peer exceeded our inventory limit
 */
#define GRAPHENE_NET_INVENTORY_LIMIT_REPORT_INTERVAL_SEC     10

// ---------------------------------------------------------------------------------------------------------------------
// Block fetching during normal operation and sync.  Owner: node_impl::fetch_items_loop() (judge_fetch_candidate(),
// choose_block_source()), node_impl::rerequest_overdue_blocks(), fetch_sync_items_loop()
// ---------------------------------------------------------------------------------------------------------------------

/**
 * During normal operation, how many blocks will be fetched from each
 * peer at a time.  A request that reaches this many blocks asks for
 * no transactions.
 */
#define GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_NORMAL_OPERATION  100

#define GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_SYNCING      200

/**
 * The most blocks one of our fetch_items messages asks for: a sync request's worth.  Our own sync requests stay within
 * it whatever maximum_blocks_per_peer_during_syncing says.
 * Basis: derived.
 */
#define GRAPHENE_NET_MAX_BLOCKS_PER_FETCH_REQUEST            GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_SYNCING

/**
 * The most blocks a peer's fetch_items message may ask for: every block of such a request is served, and a peer asking
 * for more is disconnected.  Released nodes (1.28.8, 1.28.9-rc2) ask for up to maximum_blocks_per_peer_during_syncing
 * blocks in one sync request, which an operator may set above GRAPHENE_NET_MAX_BLOCKS_PER_FETCH_REQUEST, and they take
 * an item_not_available for a sync block they asked for as a peer that lost a block it offered: they disconnect, or
 * stop fetching sync blocks from it.  So a request is served whole rather than cut at our own request size.  Each
 * block queued counts only its placeholder (GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES and its id) against the send
 * queue; node.cpp checks that one request's placeholders fit the half of the queue outside the transaction budget.
 * Basis: reasoned (ten times the default sync request).
 */
#define GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST     (10 * GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_SYNCING)

/**
 * Instead of fetching all item IDs from a peer, then fetching all blocks
 * from a peer, we will interleave them.  Fetch at least this many block IDs,
 * then switch into block-fetching mode until the number of blocks we know about
 * but haven't yet fetched drops below this
 */
#define GRAPHENE_NET_MIN_BLOCK_IDS_TO_PREFETCH               20000

/**
 * The most ids a fetch_blockchain_item_ids synopsis may hold; a longer one ends the connection before any of its ids
 * is looked up.  A synopsis (create_blockchain_synopsis_for_peer(), fork_database::get_blockchain_synopsis()) holds
 * the block before the first reversible one, then halves the distance to the newest block the node knows the peer
 * has, ids it was offered but has not fetched yet included, and may start with one more id read from the block log:
 * at most 2 + log2 of that distance.  For any 32-bit block number that is 34 ids; on mainnet (about 10^8 blocks) 29,
 * the same for a node far behind holding a full list of ids not fetched yet.  Released nodes (1.28.8, 1.28.9-rc2)
 * build it the same way.
 * Basis: reasoned (about 30 times the largest synopsis an honest node sends).
 */
#define GRAPHENE_NET_MAX_BLOCKCHAIN_SYNOPSIS_IDS             1000

/**
 * A fetch_blockchain_item_ids synopsis of more than GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS ids is long; each long one
 * a peer sends is counted for GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC (see long_synopses).  With more than
 * GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES counted, this one included, it is left unanswered and its sender
 * is asked for blocks only when no other peer has them (peer_connection::deprioritize_block_fetching()); with more
 * than GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES, the connection ends.  Shorter synopses are not counted and always
 * answered.  The threshold is about twice the longest synopsis an honest node sends (34 ids, see above; released
 * nodes 1.28.8 and 1.28.9-rc2 included, also when syncing from far behind), so honest nodes send no long synopsis and
 * reach neither rate.  An unanswered request ends at its sender's request timeout, so a node that does send long ones
 * at a sync round's pace loses the connection that way, not by our disconnect.
 * Basis: derived (from the honest synopsis length).
 */
#define GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS            64
#define GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC     60
#define GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES   2
#define GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES            10

/**
 * The most block ids a blockchain_item_ids_inventory may hold; a longer one ends the connection before any of its ids
 * is looked up.  It is the page size a node answers fetch_blockchain_item_ids with (DEFAULT_MAX_BLOCK_IDS_TO_FETCH in
 * node.hpp, also in released nodes), and no honest reply is longer.
 * Basis: derived (from the sender's page size).
 */
#define GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY             10000

/**
 * The most block ids a peer offered us for sync that we keep to fetch (peer_connection::ids_of_items_to_get); a reply
 * that would take the list over it ends the connection.  We ask for more ids only while the list holds at most
 * GRAPHENE_NET_MIN_BLOCK_IDS_TO_PREFETCH, so an honest peer takes it to that plus one page; the rest is headroom for
 * the requests made when a peer has nothing outstanding, which don't look at the list's size.
 * Basis: derived.
 */
#define GRAPHENE_NET_MAX_BLOCK_IDS_TO_GET_PER_PEER           (GRAPHENE_NET_MIN_BLOCK_IDS_TO_PREFETCH + 4 * GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY)

#define GRAPHENE_NET_MAX_NUMBER_OF_BLOCKS_TO_HANDLE_AT_ONE_TIME 200
#define GRAPHENE_NET_MAX_NUMBER_OF_BLOCKS_TO_PREFETCH           (100* GRAPHENE_NET_MAX_NUMBER_OF_BLOCKS_TO_HANDLE_AT_ONE_TIME)

/**
 * We prevent a peer from offering us a list of blocks which, if we fetched them
 * all, would result in a blockchain that extended into the future.
 * This parameter gives us some wiggle room, allowing a peer to give us blocks
 * that would put our blockchain up to an hour in the future, just in case
 * our clock is a bit off.
 */
#define GRAPHENE_NET_FUTURE_SYNC_BLOCKS_GRACE_PERIOD_SEC     (60 * 60)

// how far past our current head an advertised block id may claim to be and still be worth
// fetching.  Legitimate live adverts are at most a block or two ahead; this allows for
// generous clock skew and momentary head lag while rejecting fabricated far-future ids
#define GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS                 20

// how many blocks the client refused (block_handling_result::refused) are remembered, by block id and by legacy block
// message hash, so they are not fetched again from every peer that advertises them.  The id covers the producer
// signature and the block built on, and the client refuses a block built on another only once that one was removed
// as never applicable (not for a failure of this node alone), so no genuine block is ever refused under such an id
#define GRAPHENE_NET_REFUSED_BLOCKS_REMEMBERED                     64

// a block we asked a peer for during normal operation is asked of another peer that advertised it too once
// every request for it outstanding is past its deadline, and the peers that kept us waiting are asked for blocks
// only when no other peer has them (see peer_connection::is_block_fetching_deprioritized()), if another peer has it.
// Their requests stay outstanding, so they may still deliver, and are judged by active_ignored_request_timeout as
// before.  The first request for a block has the deadline GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS, the second
// GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS and each later one twice that of the one before (0.4 s, 1 s, 2 s, see
// block_request_deadline()), so a large block on a slow link is not downloaded again every second; no deadline is
// longer than active_ignored_request_timeout.  Only requests younger than active_ignored_request_timeout count: they
// set the next request's deadline, and they are the outstanding ones.  At most
// GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK requests for a block are outstanding: then we wait for a copy
// or until one of them ends or turns that old.  A block is propagated in well under a second, so k peers that
// withhold one in a row cost us 0.4 s and 1.4 s for k = 1, 2; with three, three requests are outstanding (the third
// one's deadline passes 3.4 s after the first request), and the next advertiser is asked only once the first request
// is too old to count, 6 s after it with the default timeout; the deadlines start again from the requests that still
// count.  A request that old no longer keeps the block from being overdue either, however long a download
// still arriving keeps it alive.  Deadlines run from when a request was written to the socket; one still in our send
// queue (the peer doesn't read what we send) is overdue GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS after it was made,
// or at its deadline if that is later.  While a copy from a peer with an outstanding request is arriving at a rate
// that completes it within active_ignored_request_timeout of the block's first request, the block is not asked of
// another advertiser before it completes (see node_impl::rerequest_overdue_blocks()): a 2 MiB block on a link of ours
// slower than about 17 Mbit/s takes longer than the first deadlines, and is not fetched two or three times at once.  A
// copy arriving slower than that holds nothing, nor does one of which no bytes came for
// GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS: a transfer that stalls is asked of another advertiser then.  A copy that
// completes after its request's deadline, when another peer's copy of the block came first, is late: it is no strike,
// it only leaves the peer deprioritized for GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC, so others are asked first next
// time (see node_impl::record_late_block_copy()).  The first copy to arrive is pushed whenever it comes, but restores
// its peer's priority only if it came within its deadline: a peer deprioritized when its block was asked of another
// advertiser stays so.  A slow peer is asked later, not punished: a slow link of ours makes every copy late, and the
// copies can't be told from withheld ones.  A block only one peer advertised is no comparison, so its copy is never
// late.
// Basis: reasoned.
#define GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS                    1000
#define GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK            3

// the deadline of the first request for a block during normal operation (see GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS):
// a block another peer advertised too is asked of it once the first peer asked hasn't delivered it within this.  A
// block of normal load (tens of kB) comes from a peer that has it well within it, so a second copy is asked only of
// blocks whose first source is slow, withholds or is far away, or whose copy is large and still arriving too slowly to
// hold the block (one arriving faster holds it, see above); each such second request costs one more copy of the block.
// Basis: reasoned.
#define GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS               400

// how much a peer's latest block delivery time (from our request being written to its copy completing) counts in the
// running average a block's sources are ranked by (see block_delivery_average, choose_block_source()): one part in this
// many.  Only copies of blocks another peer advertised too are counted; a peer with none counted is unmeasured.
// Without a new copy the average moves halfway towards the median of the averages of the connected proven peers for
// every GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC, so a peer that was slow or fast once is taken for a typical one in
// time: an average left alone never turns into the fastest.
// Basis: reasoned.
#define GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT                 4

// a peer is a slow block source while its delivery average (GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT) is more than
// GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR times that of the fastest connected proven peer that is not deprioritized, plus
// GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS (see is_slow_block_source()).  The fastest peer sets the measure, not a
// fixed deadline: a source that holds each block just under the first request's deadline
// (GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS) is never late, but next to a peer that delivers in tens of ms it is
// slow.  The margin keeps peers that all deliver within a few tens of ms, whose averages differ by jitter, from
// counting as slow next to each other.  A block's sources are ranked by speed before idleness: measured and not slow
// first, then unmeasured, then slow (see choose_block_source())
// Basis: reasoned.
#define GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR                      2
#define GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS                   50

// a block nobody was asked for yet whose only advertisers are slow sources (GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR) is
// asked of one only this long after the block was queued to be fetched (when a peer first advertised it), while a
// connected proven peer that is not slow could advertise it meanwhile and be asked instead (see
// judge_fetch_candidate()).  It is short next to the first request's deadline, so a block only slow sources have is
// asked little later than it would be at once
// Basis: reasoned.
#define GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS                   100

// a peer that set the measure of slow sources (GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR) and let
// GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS pass without advertising the block waited for, this many blocks in a row, sets
// it no more, until it advertises a block within that wait of when the block was first advertised to us (when it was
// queued to be fetched, or first requested); the next fastest proven peer sets it meanwhile, if any.  A peer that
// delivers fast but advertises blocks late (one on our LAN that relays them only after a remote peer did) so costs
// this many waits, not one on every block
// Basis: reasoned.
#define GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES                    3

// a block nobody was asked for yet is asked of a peer that never delivered us a block on its connection, or that is
// deprioritized for block fetching, only this long after the block was queued to be fetched (when a peer first
// advertised it), so a proven peer that advertises it within that time is asked instead (see judge_fetch_candidate()).
// Advertisements of a new block reach us from our peers within about one hop's latency of each other, well inside it.
// There is no wait while no connected peer that delivered us a block is out of deprioritization: there is no one to
// wait for (on a slow link every peer may be deprioritized by its late copies).
// Basis: reasoned.
#define GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS                   250

// ---------------------------------------------------------------------------------------------------------------------
// Withholding: the demotion pair and strikes.  Owner: node_impl::record_withholding_strike(),
// peer_connection::is_transaction_fetching_inhibited(), peer_connection::is_block_fetching_deprioritized()
//
// The demotion pair: a peer that kept us waiting for an item is demoted for transactions for
// GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC (asked for none) and for blocks for GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC
// (asked only when no other peer has them).  The block demotion is the longer one because it only orders the sources
// of a block, which costs an honest peer little, while block withholding delays the chain.  Strikes are spaced one
// transaction demotion apart, so a block demotion spans several of them.
// ---------------------------------------------------------------------------------------------------------------------

// a peer that answers item_not_available for an item it advertised to us is asked for no transactions for
// GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC, and for blocks only when no other peer has them for
// GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC.  Such an answer is a strike only once the item turns out to be available
// elsewhere: another peer delivers it and the chain accepts it (a transaction it validated, or a block pushed onto the
// chain we follow) within GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC of the answer.  An honest peer answers so for an
// item that left its cache, and so would every other peer it had reached, so an item nobody delivers costs the peers
// that answered for it only the demotion.  For a transaction, it is a strike only from a peer that says its
// transaction cache keeps items for a fixed time (GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME); from any other it is
// only the demotion.  A peer that advertises ids nobody has is not disconnected for it: the
// demotion leaves it one request window of transactions per GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC, and blocks
// only when no other peer has them; its advertisements stay within GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER; a
// request it never answers ends its connection at the request timeout; and while our head is behind, the peer
// expansion (GRAPHENE_NET_DEFAULT_PEER_EXPANSION_TIMEOUT_SEC) replaces peers that deliver no block.  Strikes count one
// per GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC at most.  At
// GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES strikes with no requested item delivered in between that passed validation
// (a transaction the chain accepted, or a block pushed onto the chain we follow) it is disconnected, unless the
// withholding disconnect breaker below is tripped.  Each strike is forgotten GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC
// after it was made: a peer in sync is rarely the first to advertise an item, so it rarely delivers one to clear them.
// One whose replies to us are backed up says it is busy instead (item_busy_message, to a peer that says in its hello it understands it), which
// is no strike when it defers its replies (GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES).  A
// late or slow block copy is no strike (see GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS), and a request the peer doesn't
// answer at all ends its connection at the request timeout (see GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS).
// Basis: reasoned.
#define GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC                 10
#define GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES                  3
#define GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC             600

// how long an item_not_available answer waits for another peer to deliver the item (see above): as long as we keep the
// advertisement it answered for (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES), after which the item is fetched from
// nobody.  At most GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS answers wait, node-wide; past that the oldest is
// forgotten, which costs its peer no strike.  An answer is an item id, a node id and a time, about 150 bytes held.
// Basis: derived (the inventory window; the bound is about 10 MB).
#define GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC               (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * 60)
#define GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS               (64 * 1024)

// circuit breaker for strike disconnects, with the semantics of the invalid-block breaker: past COUNT disconnects for
// strikes within WINDOW seconds, a peer at GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES is kept, demoted, until the window
// drains.  Many peers withholding at once more likely means our own state or link is off (every peer's cache emptied
// by a burst of blocks, say) than that many withholding peers; the first strike kept so is logged, once per tripping.
// Basis: reasoned.
#define GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT          5
#define GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_WINDOW_SEC     60

// a peer that answers busy (item_busy_message) for transactions we asked it for is busy from those requests until it
// delivers a transaction (see transaction_busy_time); busy for more than half of a window this long, it is demoted for
// transactions (GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC), with no strike.  An honest peer is busy while its replies
// to us are backed up, which a few seconds of deliveries end
// Basis: reasoned.
#define GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC                   30

// how long a peer that kept us waiting for a block (past its deadline, an item_not_available answer, a copy that
// completed past its deadline, or a block whose body didn't match its header while the breaker kept it) is asked for
// blocks only when no other peer has them (see peer_connection::is_block_fetching_deprioritized()); the second of the
// demotion pair above.
// Basis: reasoned.
#define GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC                   60

// how often, at most, a node warns that it struck a peer for withholding items or disconnected one for its strikes;
// the strikes and disconnects in between are counted in the next warning (all of them are counted in the p2p
// statistics' "withholding" report)
#define GRAPHENE_NET_WITHHOLDING_WARNING_INTERVAL_SEC              60

// how often, at most, a node warns that it answered a peer's transaction requests as not available
// because the replies already waiting for that peer's send queue are at their limit; the requests
// answered so in between are counted in the next warning
#define GRAPHENE_NET_NOT_AVAILABLE_WARNING_INTERVAL_SEC            60

// ---------------------------------------------------------------------------------------------------------------------
// Liveness: request timeouts, the slow-reader rule, stall recovery, and the disconnect breakers.
// Owner: node_impl::terminate_inactive_connections_loop() (judge_handshaking_connection(), judge_active_connection()),
// node_impl::restart_sync_if_head_stalled(), node_impl::expand_peers_while_starved()
//
// Three rules act when our head has not advanced for 60 s, and don't overlap.  In every pass of
// terminate_inactive_connections_loop() the breaker override comes first and drops only peers whose blocks were
// rejected while a breaker held them; peer expansion comes last but one and adds peers when none
// delivers blocks, with a window that must be longer than the restart's; the sync restart comes last and asks the
// peers we keep.
// ---------------------------------------------------------------------------------------------------------------------

/**
 * Default active_ignored_request_timeout_microseconds, in seconds.  When we request a block or transaction from a
 * peer, this timeout determines how long we wait for them to reply before we give up and drop it, so the item is
 * asked of another peer.  Increased to 6 from 1 in steem #1660 due to heavy load.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS    6

/**
 * A requested transaction times out (and the peer is dropped) once active_ignored_request_timeout_microseconds have
 * passed both since we asked for it and since the peer last delivered one we asked for, so a peer delivering a large
 * window over a slow link keeps it, but one answering that it doesn't have them does not.  Other items the peer
 * delivers don't extend a block's request (see GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING).  However
 * steadily the peer delivers others, a transaction still
 * outstanding this many timeouts after we asked for it times out too.  With the default 6 s timeout that is 18 s,
 * well within GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES, so the peer is dropped while the records of who else
 * advertised what it held are still there to ask them.  18 s receives what a peer may owe us at the estimated
 * transaction size (its queued reply budget and our byte window, 1 MiB) at about 0.5 Mbit/s, and the most it may
 * defer after a jump in size (GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER) at about 4 Mbit/s; a
 * slower link is dropped and what it held is fetched from the others.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_TRANSACTION_REQUEST_TIMEOUTS_WHILE_DELIVERING 3

/**
 * A block request during normal operation times out active_ignored_request_timeout after it was made or after bytes
 * of a block message from the peer last arrived, whichever is later (see requested_items::timed_out()): a large
 * block downloading over a slow link of ours is not the peer ignoring us.  But a block still outstanding this many
 * timeouts after we asked for it times out however it arrives (12 s with the default 6 s timeout, four blocks late).
 * So a peer whose block bytes keep arriving at a rate that completes it within that ceiling is not dropped.  A
 * request this extends takes no place among a block's outstanding requests (GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK),
 * so it doesn't delay asking the block's other advertisers.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING 2

/**
 * The slow-reader rule: an active peer to which we have had something to send, and of which nothing has been written
 * to its socket, for this many seconds is disconnected: it doesn't read what we send.  Transaction replies and
 * inventory waiting outside the send queue for it to drain count as something to send, since one of them is queued
 * whenever the queue empties.  Progress is seen one socket write (at most GRAPHENE_NET_CONNECTION_BUFFER_SIZE) at a
 * time, not one message, so a slow link carrying a large block keeps the connection, and so does a peer back from a
 * brief stall.  The other bound on a slow reader is GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES, which closes the
 * connection at once when a message would take the queue over it.
 * Basis: reasoned.
 */
#define GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC               60

/// a peer we asked to close its connection that hasn't done so this many seconds later is disconnected forcibly
#define GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT                 20
/// a connection whose hello we refused is closed once our messages to it are written, or this many seconds after we
/// asked it to close, whichever comes first
#define GRAPHENE_NET_REFUSED_HELLO_CLOSE_SEC                 2
/// a connection whose closing didn't finish this many seconds after it was terminated is deleted
#define GRAPHENE_NET_FAILED_TERMINATE_TIMEOUT_SECONDS          120

// circuit breaker for invalid-block punitive disconnects: if we find ourselves kicking more
// than COUNT peers within WINDOW seconds for offering "invalid" blocks, the far more likely
// explanation is a systemic event (fork storm, local latency, a bug of ours) than that many
// simultaneous attackers -- stop disconnecting and fall back to reconciliation until the
// window drains.  The 2026-07-09 incident was exactly this signature: hundreds of honest
// peers punished in minutes, every rejection a false positive.
// Basis: reasoned.
#define GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT        5
#define GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_WINDOW_SEC   60

// a separate breaker with the same semantics for disconnects over a block whose body doesn't
// match its header's merkle root.  Such a copy says nothing about the block itself, only about
// the peer that sent it, so it doesn't count toward the breaker above; and a burst of them
// (which could be a local decoding bug) stops these disconnects instead of isolating the node
#define GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT        5
#define GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC   60

// a peer that delivered a sync block the client refused for its producer (block_handling_result::refused_producer)
// listed that block as part of its chain, which so can't be ours: the peer is disconnected (behind the invalid-block
// breaker) and may not take a slot again, dialed or dialing us, for this long.  A live copy of such a block is no strike:
// honest peers relay blocks of other branches without checking them
// Basis: reasoned: much longer than a sync round, so the peer doesn't offer the same chain again at once
#define GRAPHENE_NET_REFUSED_PRODUCER_PEER_BAN_SEC                 3600

// the live blocks of one peer the client may refuse (blocks of other branches that can't be valid there or can't be
// switched to, blocks on our head whose producer signature doesn't match) in a window of
// GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC; past it, until the window ends, a live block of that peer that doesn't
// build on our head is ignored without being handed to the client, which reads the block's branch to check it.  No
// strike either way: honest peers relay such blocks.  Blocks kept unchecked don't count
// Basis: reasoned: a refused block every three slots of the window, far more than an honest peer relays of branches
// that can't win
#define GRAPHENE_NET_MAX_REFUSED_LIVE_BLOCKS_PER_PEER              20
#define GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC                60

// the blocks of one peer, live ones and sync ones it delivered, the client may keep unchecked (blocks of other branches
// that a rule of their check that depends on the state doesn't let pass, block_handling_result::kept_unchecked) in a
// window of GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC; past it, until the window ends, a live or sync block of that
// peer that doesn't build on our head is ignored without being handed to the client, as past
// GRAPHENE_NET_MAX_REFUSED_LIVE_BLOCKS_PER_PEER (a sync block as one that came too late to link). No strike either way
// Basis: reasoned: twice the blocks of one branch in the window, while an honest peer relays the blocks of the branch
// it is on and doesn't relay or offer for sync blocks it keeps unchecked itself
#define GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER                 40

// stall rule 1, the breaker override: if the invalid-block disconnect breaker has been keeping peers whose blocks we
// rejected, but our head hasn't advanced for this long, the breaker's systemic-blip assumption is
// falsified -- those peers may be all that's occupying our slots while none of them can
// feed us the chain.  Revoke the deferral and disconnect them so the connect loop can
// find replacements.
// Basis: reasoned.
#define GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC                    60

// stall rule 2, the sync restart: the far-future filter above assumes head lag is momentary.  If our head has not advanced
// for this long while an established peer keeps advertising blocks past the grace window,
// the likelier explanation is that we fell behind (e.g. the chain thread stalled long enough
// for the network to get more than GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS ahead) than
// that the peer is fabricating ids.  Since adverts are dropped before they are recorded and
// sync otherwise only restarts on a new connection, such a node would stay behind until its
// next new peer.  Instead we restart sync with the advertising peer, at most once per this
// interval per peer.  Also the minimum spacing between such restarts for one peer.
// A peer that knows we are behind advertises nothing to us, so the same interval also
// restarts sync with every active peer that may be ahead of us once our head has not
// advanced for it and nothing we asked for is outstanding, advertisement or not.
// Only a block a peer delivered that we pushed onto the chain we follow counts as our head
// advancing here: a producer on a shorter branch moves its head with its own blocks, and
// would otherwise never restart sync with the peers on the longer one.
// Basis: reasoned.
#define GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC                       60

// stall rule 2b, the far-ahead restart: a peer that keeps advertising blocks past the grace window
// (GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS), each further past our head than the last, is most likely on a longer
// branch than ours, e.g. after a split healed and its answer to a synopsis said we were in sync.  Once it advertised
// this many such blocks since we last restarted sync with it on their account, we restart sync with it (send it a
// fresh synopsis) instead of only dropping them, whether our head moves or not.  An advertisement repeating a block
// number it advertised already doesn't count
// Basis: reasoned: about three block intervals of a branch that keeps growing past ours; fabricated ids cost one
// synopsis exchange per GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC at most
#define GRAPHENE_NET_FAR_AHEAD_ADVERTISEMENTS_BEFORE_RESYNC        3

// the least time between two far-ahead restarts of sync with one peer (stall rule 2b).  Shorter than
// GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC, so a producer whose own blocks keep its head moving switches to a longer
// branch sooner than the stall rule would restart sync
// Basis: reasoned.
#define GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC                          30

// a sync with a peer that made no progress for this long (since it started, the peer sent us no list of ids and
// delivered us no sync block) no longer keeps the far-ahead restart (stall rule 2b) off: a peer that started a sync
// and then answers nothing, or whose offered blocks we no longer ask it for, would otherwise keep us on our branch
// for as long as it stays connected.  A restart this allows keeps a peer whose sync blocks we stopped fetching
// (inhibit_fetching_sync_blocks) so
// Basis: reasoned: five default request timeouts (GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS), so a sync whose
// requests are answered in time is not restarted; at most one synopsis exchange per that interval, as
// GRAPHENE_NET_FAR_AHEAD_RESYNC_SEC
#define GRAPHENE_NET_STUCK_SYNC_SEC                                30

// the sync loop asks a peer for sync blocks only when nothing we asked it for is outstanding, and waits for our
// transaction requests to it to end (see node_impl::on_item_request_ended()).  A relay that always has one of them
// outstanding is asked once it has waited this long with only transactions outstanding
// Basis: reasoned: longer than one transaction request may take (GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS),
// so a peer whose requests end is asked when they end, and two block intervals at most of a sync that waits
#define GRAPHENE_NET_SYNC_WAIT_FOR_TRANSACTIONS_SEC                6

// stall rule 3, peer expansion: default node_configuration::peer_expansion_timeout, N seconds:
//   1. When it starts: our head is behind (older than GRAPHENE_NET_HEAD_BEHIND_SEC) and no peer has
//      delivered us a block that we pushed for N s.
//   2. The trial: every current peer is kept, and the node dials up to GRAPHENE_NET_PEER_EXPANSION_EXTRA_CONNECTIONS
//      extra peers, preferring hosts it holds no connection to.  They get N s to deliver a block.  A peer that dials
//      us meanwhile is no extra peer.
//   3. The outcome:
//      - an original peer, or one that dialed us, delivers: the original ones are kept, the extra ones that
//        delivered nothing are closed;
//      - otherwise an extra peer delivers: it is kept, and one old peer that delivered nothing is closed for each
//        extra one that delivered, down to the desired number of connections at most; peers syncing from us, peers
//        that advertised a pushed block and peers the operator configured are not;
//      - none delivers: the extra peers are closed and the original ones are kept.
//      A peer closed here may connect again at once, and counts no failed attempt.
//   4. Cooldown: the next trial starts no sooner than N s after the previous one ended.
// 0 disables it.  Longer than GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC, so restarting sync with the peers we have is
// tried first.
// Basis: measured (live check on loopback: a behind node whose peers delivered nothing dialed a serving candidate after
// 90 s, synced from it and closed only peers that delivered nothing, down to the desired number; on a halted chain it
// kept every peer and expanded once per 180 s; in sync it never expanded; no peer that delivered blocks was closed).
#define GRAPHENE_NET_DEFAULT_PEER_EXPANSION_TIMEOUT_SEC            90

// how many connections past those it holds (and past desired_number_of_connections) a peer expansion dials at most;
// maximum_number_of_connections and the per-host limit still hold
// Basis: reasoned.
#define GRAPHENE_NET_PEER_EXPANSION_EXTRA_CONNECTIONS              4

// a peer expansion starts only while our head block is older than this, and silent-peer replacement runs only
// while it is not (the gap at which the chain plugin leaves live sync): a node in sync gets its blocks, and most
// of its peers never deliver or advertise one first, so their silence says nothing about them
#define GRAPHENE_NET_HEAD_BEHIND_SEC                               60

// silent-peer replacement leaves at least this many active connections, idle or not, and at least half of
// node_configuration::desired_number_of_connections
#define GRAPHENE_NET_SILENT_PEERS_KEPT_AT_LEAST                    2

// stall rule 4, silent-peer replacement: default node_configuration::silent_peer_disconnect_timeout: while our head is
// not behind (the opposite of peer expansion's condition), a peer that for this long relayed us no block and no block
// or transaction inventory, and asked us for no block ids and no items, is disconnected if the connect loop dials a
// candidate in its place (we hold no more connections than desired), and may not take a slot again for as long.  Silence
// counts from when our head became current at the earliest.  A peer syncing from us or downstream of us only asks, so
// asking counts; keepalives and addresses don't.  It leaves GRAPHENE_NET_SILENT_PEERS_KEPT_AT_LEAST peers, or half the
// desired ones, and never replaces a peer the operator configured.
// 0 disables it.
// Basis: unvalidated.
#define GRAPHENE_NET_DEFAULT_SILENT_PEER_DISCONNECT_TIMEOUT_SEC    (30 * 60)

// ---------------------------------------------------------------------------------------------------------------------
// Caches, monitoring and logging.  Owner: node_impl (message cache, statistics_report_loop(), bandwidth_monitor_loop())
// ---------------------------------------------------------------------------------------------------------------------

/**
 * When we receive a message from the network, we advertise it to
 * our peers and save a copy in a cache were we will find it if
 * a peer requests it.  We expire out old items out of the cache
 * after this number of blocks go by.
 *
 * Recently lowered from 30 to match the default expiration time
 * the web wallet imposes on transactions.
 */
#define GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS        20

/**
 * The transaction message cache keeps each transaction this long after it was cached (or refreshed), however many
 * blocks pass: a transaction we advertised stays servable for longer than a peer keeps our advertisement as a fetch
 * candidate (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES), with room for the advertisement's own delay in our inventory
 * loop and the peer's request timeout.  It holds at most GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_MAX_BYTES of
 * transactions; past that the oldest are dropped first, those the client said not to relay (cached so they are not
 * fetched again, not advertised) before any we advertised, so a held flood doesn't make the advertised ones leave
 * the cache before peers ask for them.  The block message cache keeps the block clock
 * (GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS).
 * Basis: derived (the inventory window plus 30 s; GRAPHENE_NET_MAX_TRX_PER_SECOND for 90 s at about 1.4 KiB each).
 */
#define GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_DURATION_SEC  (GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES * 60 + 30)
#define GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_MAX_BYTES     (128 * 1024 * 1024)

/**
 * Number of transactions the transaction message cache's message hash index is sized for
 * when the node starts, so it does not rehash on the p2p thread while the cache fills.
 * It covers GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS blocks of about 13k
 * transactions each (over 4k tx/s); a busier network still works, the index just
 * grows once more.  Costs one bucket pointer per item, 2 MB.
 * Basis: derived.
 */
#define GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_EXPECTED_SIZE (256 * 1024)

#define GRAPHENE_NET_PRUNE_FAILED_IDS_MINUTES                  15

#define GRAPHENE_NET_BANDWIDTH_MONITOR_INTERVAL_SECONDS        1

#define GRAPHENE_NET_DUMP_NODE_STATUS_INTERVAL_MINUTES         1

/**
 * How often the node writes its p2p statistics (fetch scheduling, transaction handoff, send batching,
 * request sizing) to the GRAPHENE_NET_STATISTICS_LOGGER logger, when that logger is enabled for info
 */
#define GRAPHENE_NET_STATISTICS_REPORT_INTERVAL_SEC          30
#define GRAPHENE_NET_STATISTICS_LOGGER                       "p2p_stats"

/**
 * One in this many transactions, chosen by message hash so every node picks the same ones, is logged with
 * a real-clock timestamp when received and when broadcast, to the GRAPHENE_NET_RELAY_SAMPLE_LOGGER logger
 * when that logger is enabled for info
 */
#define GRAPHENE_NET_RELAY_SAMPLE_ONE_IN                     64
#define GRAPHENE_NET_RELAY_SAMPLE_LOGGER                     "p2p_relay_sample"
