# libraries/net: the p2p layer

This document describes how the p2p layer moves transactions and blocks, which limits bound it, in what order it
disconnects peers, and which options an operator can set. It describes limits and their purpose; it is not a record
of the attacks some of them answer. Each limit is defined in `include/graphene/net/config.hpp`, grouped by the
subsystem that owns it, and each `node_configuration` option in `include/graphene/net/node_configuration.hpp`.
Keep this document, `config.hpp` and the code in step: a new limit or option gets a row in the tables below.
`check_readme_constants.sh` lists each define of `config.hpp` without a row in the tables, and each row naming none.

## Files

| File | What it holds |
|---|---|
| `node.cpp` | `node_impl`: the loops (connect, fetch items, fetch sync items, advertise inventory, terminate inactive connections), message handlers, and the policy functions and classes declared in `node.hpp` |
| `peer_connection.cpp` | one connection: send queue, held-back replies and inventory, what was requested from the peer and advertised by it |
| `message_oriented_connection.cpp`, `stcp_socket.cpp` | framing and the encrypted socket |
| `peer_database.cpp` | known peer addresses and their last connection outcome |
| `core_messages.cpp` | message types |

All of `node_impl` and `peer_connection` runs on the p2p thread (fc cooperative tasks). Transaction validation runs
on the chain's threads and reports back through a completion queue; blocks are pushed to the chain through the
delegate.

## Transaction and block paths

```
 Peer A (sender)                                         Node B (receiver)
 ---------------                                         -----------------
 new transaction validated
   |
   v
 advertise_inventory_loop
   |  ids per peer
   v
 send_transaction_inventory --(queue <= budget)--> [send queue] ==item_ids_inventory==> on_item_ids_inventory_message
   |  else held back (ids/age bounded)                                                     |  record per peer (inventory window)
   |                                                                                        v
   |                                                                          _items_to_fetch + peer fetch candidates
   |                                                                                        |
   |                                                                                        v
   |                                                                fetch_items_loop pass:
   |                                                                  gate (pending pool, bytes on their way, minimum)
   |                                                                  window (per-peer items/bytes, in-flight cap)
   |                                                                  turns (one item per peer per turn)
   |                                                                  judge candidate (block source ranking)
   |                                                                                        |
 on_fetch_items_message <==================== fetch_items ==================================+
   |  transactions: send_transaction_reply
   |    queued while queue <= budget, else held back (count/bytes bounded; busy answer past that)
   |  blocks: send_block_message (placeholder, built near the front, ahead of transaction traffic)
   v
 [send queue] --batched writes--> socket ==trx / block==> process_trx_message --> submit to chain (never waits)
                                                          process_block_message --> push block to chain
                                                                  |
                                                                  v
                                            validated: cache, advertise to our peers (the path repeats)
```

Blocks are also advertised by id and fetched the same way; a block is asked of a proven advertiser first, and of
those by speed, then idleness: a measured one that is not a slow source, then an unmeasured one, then a slow source,
the lowest running average delivery time first (`block_delivery_average`: request written to copy complete, one part in
`BLOCK_DELIVERY_AVERAGE_WEIGHT`, counted only for blocks another peer advertised too, moving halfway towards the median
of the connected proven peers' averages every `BLOCK_FETCHING_DEMOTION_SEC` without a copy). A slow source is one whose
average is more than `SLOW_BLOCK_SOURCE_FACTOR` times that of the fastest connected proven peer plus
`SLOW_BLOCK_SOURCE_MARGIN_MS`; a peer that let `FASTER_BLOCK_SOURCE_WAIT_MS` pass without advertising the block waited
for `FASTER_BLOCK_SOURCE_MISSES` (3) blocks in a row sets that measure no more until it advertises a block within that
wait. A block nobody was asked for yet goes to a peer that never delivered one, or a deprioritized one, only after
`PROVEN_BLOCK_SOURCE_WAIT_MS` (at once while no proven peer that is not deprioritized is connected), and to a slow
source only after `FASTER_BLOCK_SOURCE_WAIT_MS`, so a better peer that advertises it meanwhile is asked instead. A block is re-asked of another advertiser when its requests pass their deadlines
(`rerequest_overdue_blocks()`: 0.4 s for the first (`SECOND_BLOCK_SOURCE_DEADLINE_MS`), 1 s for the second, doubling
after; asked at 0.4 and 1.4 s, and with `MAX_OUTSTANDING_REQUESTS_PER_BLOCK` (3) outstanding the next only once the
first request is past the request timeout, at 6 s by default). Deadlines run from when a request was written; one still in our
send queue (a peer that doesn't read) is overdue `BLOCK_REREQUEST_TIMEOUT_MS` after it was made. None is longer than
the request timeout; only requests younger than the request timeout count, towards the outstanding ones and towards the
next request's deadline. While a copy is arriving at a rate that completes it within the request timeout of the block's
first request, the block is not re-asked before then; a copy arriving slower holds nothing, nor does one of which no
bytes came for `BLOCK_REREQUEST_TIMEOUT_MS` (a stalled transfer is re-asked then). A block message arriving from a peer
is taken for the copy of the first of its written block requests (`requested_items::oldest_written_block_request()`),
so it holds no block requested after that one. A peer that kept us waiting while another peer advertised the block,
and a copy that completes past its request's deadline after another peer's copy came, is late: it is no strike and no
disconnect, it only leaves the peer deprioritized for blocks for
`BLOCK_FETCHING_DEMOTION_SEC`, so others are asked first next time; a first copy past its deadline is pushed, but lifts
no such demotion. A slow peer is asked later, not punished. Strikes
come only from item_not_available for an item the peer advertised (and item_busy from a peer that doesn't defer its
replies), and only once another peer delivered that item and it passed validation within
`UNAVAILABLE_ANSWER_LIFETIME_SEC` of the answer (`record_item_shown_available()`); until then, and for an item nobody
delivers, the answer only demotes the peer. For a transaction the answer is a strike only from a peer whose hello says
its transaction cache keeps items for a fixed time (`HELLO_KEEPS_TRANSACTIONS_BY_TIME`); a node whose cache expires by
block count can lose a transaction within seconds of advertising it, so its answer only demotes it. Blocks are judged
alike from every peer. An honest peer answers so for an item that left its cache, as would every
other peer it reached. A peer that advertises ids nobody has is so not disconnected for it: the demotion leaves it one
request window of transactions per `UNAVAILABLE_ITEM_DEMOTION_SEC`, and blocks only when no other peer has them; its
advertisements stay within `MAX_TRANSACTION_INVENTORY_PER_PEER`, a request it never answers ends its connection at the
request timeout, and while our head is behind the peer expansion replaces peers that deliver no block. Strikes are
cleared only by a delivery that passed validation (a transaction the chain accepted, or a block pushed onto the chain
we follow); a fast-confirm the chain ignored is no such delivery, and shows no other peer withheld it. Past `WITHHOLDING_DISCONNECT_BREAKER_COUNT` strike disconnects within its window, a peer at
`MAX_UNAVAILABLE_ITEM_STRIKES` is kept, demoted, and the first one kept so is logged. A late block copy and a strike
stay separate: the first is never the second. During sync,
`fetch_sync_items_loop` requests ranges of blocks by id from peers ahead of us instead.

The node asks its delegate only about blocks (`has_item()`), which the p2p plugin answers without the chain's lock.
The witness plugin, on the chain's writer thread and under the write lock, doesn't wait for the p2p thread either: it
hands its blocks and fast-confirm transactions over with `broadcast_without_waiting()`, and the p2p thread broadcasts
them in the order they were handed over (from `node::close()` on, they are dropped). API callers still wait for the p2p
thread with `broadcast()`.

## What is held back, and where

| Structure | Side | Bound | Age bound |
|---|---|---|---|
| inventory to advertise, per peer (`peer_connection::_deferred_transaction_inventory`, fast-confirms in `_deferred_fast_confirm_inventory`) | sender | `MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER`, both together | `MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS` |
| replies to send, per peer (`peer_connection::_deferred_transaction_replies`) | sender | `MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER`, `MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER` | the slow-reader rule (60 s without a write) |
| inventory advertised to us that we couldn't record yet (`transaction_inventory_deferred`) | receiver | `MAX_TRANSACTION_INVENTORY_PER_PEER` | `MAX_INVENTORY_SIZE_IN_MINUTES` |
| fetch candidates, per peer (`fetch_candidate_queue`) | receiver | what the peer advertised | the message cache duration |
| items to fetch, node-wide (`_items_to_fetch`) | receiver | what peers advertised | the message cache duration |
| the gated minimum (`fetch_minimum_schedule`) | receiver | `MIN_TRANSACTIONS_PER_GATED_FETCH` | per `TRANSACTION_FETCH_GATE_RECHECK_MS` |

## The transaction budget

`GRAPHENE_NET_TRANSACTION_BUDGET_BYTES` (512 KiB, half of the 1 MiB send queue limit) is the one value behind four
limits: the replies and the inventory a sender queues for a peer, and the bytes one of our requests, and all our
requests to a peer, may expect back. A queued block counts only its small placeholder against the send queue: it is
built when it nears the front, so block bytes never use the queue's limit and need no share of it. The other half of
the queue is headroom for the messages built when queued (sync item id inventories, address lists, requests), for
the one transaction a reply may queue past the budget, and for older peers that queue a whole reply at once.
A transaction may be as large as the head block allows: the voted `maximum_block_size - 256`, at most
`HIVE_MAX_BLOCK_SIZE - 256` (2 MiB - 256), which fits in a message and in the bytes of replies that may wait for one
peer (both checked at compile time). A reply larger than the budget takes the queue's one place outside its limit, whatever
else is queued, once the large message before it is written; what is queued with it is held to the limit without it,
and the replies behind it to the budget without it. While any reply waits, transaction inventory is not queued, so
the transaction traffic ahead of it drains: a large reply waits for at most the queue and one large message, and no
flood of small traffic holds it back. Fast-confirms' inventory is the exception: the node tells a fast-confirm by the
transaction it holds (one `witness_block_approve` operation) and hands its id over with
`peer_connection::send_fast_confirm_inventory()`, which queues it while replies wait, ahead of the queued transaction
traffic as block traffic is, within `MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES` (the budget and 16 KiB). A
fast-confirm that waited for a peer's replies to drain could miss the time it helps its block, and a peer that keeps
its waiting replies at their bound would hear of none. The other half of the queue covers that 16 KiB.

Every queued message counts `QUEUED_MESSAGE_OVERHEAD_BYTES` (128) beside its body, for its queued object and its slot
in the queue, in the limit and in every comparison of the queue's size (the budgets, the full-batch flush). No message
is free: a peer whose requests are answered with nearly empty messages, and which doesn't read them, reaches the
limit after at most 8192 of them and is disconnected, so the 1 MiB covers the queue's memory, objects included.
A node asking as this one does keeps at most `MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER` (800) transactions outstanding with a
peer, and a 1.28 node at most 100, asked only once its earlier ones are answered; so the answers to them that are not
transactions (item_busy, item_not_available, 152 bytes each in the queue) hold at most about 119 KiB, beside the 512 KiB
reply budget and the placeholders of one block request (148 bytes each): about 29 KiB for a request of 200 blocks,
about 289 KiB for the largest one served (`MAX_BLOCKS_PER_SERVED_FETCH_REQUEST`, 2000), inside the limit.

## Block requests a peer sends

The node serves every block of a fetch_items request for up to `MAX_BLOCKS_PER_SERVED_FETCH_REQUEST` (2000) blocks,
each queued as a placeholder and looked up when it nears the front of the queue, and answers an id it has no block
for with item_not_available. A request for more blocks ends the connection. Its own requests ask for at most
`MAX_BLOCKS_PER_FETCH_REQUEST` (200) blocks, whatever `maximum_blocks_per_peer_during_syncing` says. Released nodes
(1.28.8, 1.28.9-rc2) ask for up to `maximum_blocks_per_peer_during_syncing` blocks in one sync request, which an
operator may set above 200, and serve requests of any size; such a request is served whole rather than cut at 200,
because a released node takes an item_not_available for a sync block it asked for as a peer that lost a block it
offered, and disconnects from it (or, while it thinks that peer needs its blocks, stops fetching sync blocks from it).
A released node set above 2000 loses its connections to this node when it syncs. Transaction requests keep their cap,
`MAX_TRANSACTIONS_PER_FETCH_REQUEST` (1600): released nodes ask for at most 100 transactions at a time.

## What a connection holds toward a slow reader

A peer that reads slowly, or not at all, until the slow-reader rule (60 s without a write) disconnects it, keeps
this much alive on the sending side of its connection:

| What | Bound | Memory |
|---|---|---|
| the send queue | `MAXIMUM_QUEUED_MESSAGES_IN_BYTES` (1 MiB), each message counting its body and `QUEUED_MESSAGE_OVERHEAD_BYTES` (128) | the connection's own, but for queued transactions (counted by their serialized size, though shared) |
| the one message outside the queue's limit | a transaction up to `HIVE_MAX_BLOCK_SIZE - 256` | shared: a transaction's serialization |
| the batch being written | `MAXIMUM_BATCHED_SEND_BYTES` (64 KiB) of messages and the one crossing it | transactions shared; other messages the connection's own, a block a copy of its (compressed) serialization built at send time |
| the socket's write buffer | `CONNECTION_BUFFER_SIZE` (64 KiB), which stages each batch instead of a private copy of it | the connection's own |
| transaction ids waiting to be advertised | `MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER` ids of 20 bytes (512 KiB) | the connection's own |
| requested transactions waiting for the queue | `MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER` (8 MiB) of serialized transactions, `MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER` pointers | shared with the transaction cache, but kept alive after the cache evicts them |
| blocks looked up ahead of their turn | `BLOCK_MESSAGES_PREPARED_AHEAD` (4) blocks of up to `HIVE_MAX_BLOCK_SIZE` | shared with the block cache, but kept alive, with the compressed form made for the peer, until written |

So a slow reader holds at most about 1.6 MiB of the connection's own memory beside the built copy of one block, and
keeps alive up to 8 MiB of waiting transactions, one transaction outside the queue's limit and four blocks.

## Transactions in flight

`maximum_transactions_in_flight` (default 10,000) is a safety cap on the transactions received from peers and not
yet validated. A transaction we asked for is always submitted for validation at once, so the peer's read loop never
waits and its blocks are read as they arrive. A fetch pass counts against the cap the transactions waiting for
validation, those requested and not received yet, and those it requests itself: each peer's window is at most the room
left (`transaction_fetch_window()`), and the pass stops requesting transactions once the room is used up, so the
count never exceeds the cap however many peers there are. A validation result after a pass that used up the room
wakes the next one. Each peer's share of that count is bounded too: the transactions it delivered that wait for
validation and those requested from it and not received yet are at most `MAX_UNJUDGED_TRANSACTIONS_PER_PEER` (1,600,
twice the item window). A peer at it is asked for no more transactions, and is kept, its blocks fetched as always, until
validation results bring it below; the first such result wakes the fetch loop. With the default cap of 10,000, one
peer so takes at most about a sixth of it, and the cap is reached only with seven peers at their bound; a cap set
below 1,600 is reached first. With the fetch gate off, the default, these bounds and the
per-peer windows bound how much the node takes in ahead of validation. With a gate threshold set, the gate's headroom
(which counts the bytes being validated) normally keeps the count far below the cap; the cap then matters when
validation stops while the gated minimum keeps fetching. The statistics
report counts the times the cap was reached and for how long (`handoff.limit_waits`, `handoff.limit_wait_us`).

A transaction is given to the worker threads, which recover its signatures ahead of validation, only once the node
checked that it asked for it. A fast-confirm (a transaction holding a `witness_block_approve_operation`) is not given to
them at all: the client checks its one signature only when the approval can change something. One that is not that
operation alone with one signature, in at most `hive::chain::max_fast_confirm_transaction_size` (1,024) packed bytes,
is refused before any key is recovered: the item is recorded as failed, so it is not fetched again, and the peer is
kept, as older nodes relay such messages. Only the bytes a transaction was decoded from count, as only they make its
message hash; bytes a `trx_message` carries past them are dropped at decoding, neither kept nor relayed, so a padded
copy of an approval is taken as the approval itself and does not keep the node from it.

Neither is a transaction with more signatures than the authorities it requires can use
(`hive::chain::max_pending_transaction_signatures()`): the authority check matches keys in the authorities the
operations require and in at most `HIVE_MAX_SIG_CHECK_ACCOUNTS` (125) account authorities nested in them, each
matching at most `HIVE_MAX_AUTHORITY_MEMBERSHIP` (40) keys, and one key per required witness, so a transfer takes at
most (1 + 125) * 40 = 5,040. At 65 bytes a signature, only a voted block size above about 320 KiB makes room for more.
Such a transaction is recorded as failed and the peer kept; the client refuses it the same way at the API and in its
pending path, and judges it in a block by the authority check alone. No peer is penalised for a transaction the client
refuses.

The client's writer serves blocks first, then fast-confirms (one `witness_block_approve_operation` of the shape above),
then the other transactions, each in the order handed over. Each sender, the peer that delivered them, has at most
2 * `HIVE_MAX_WITNESSES` fast-confirms in that lane; its further ones take the ordinary queue, so one sender's do not
delay another's. While any of a sender's waits there, its later ones follow it into the ordinary queue rather than
taking the lane again as it drains, so each sender's fast-confirms are applied in the order they came: one applied ahead
of older ones would make their blocks irreversible, and those would then be ignored.

## Relaying and the fetch gate

The client tells the node with each transaction it validated whether to relay it (`transaction_validated_callback`).
It says a fast-confirm was ignored (its witness is not on the schedule, its block is already irreversible, or one at
least as new is recorded), which it decides before checking the signature: the node drops it quietly, as unpatched
peers relay such approvals, and doesn't fetch it again; the broadcast API refuses such an approval with an error
(`chain_plugin::accept_transaction()`), so it is never advertised. The client says not to relay
a transaction that is not privileged (`resource_credits::is_privileged_transaction()`) and has more relayed
pending ahead of it than the relay limit (`database::relay_limit()`): `rc-flood-relay-percent` (default 75) of the
pool at which the RC flood surcharge engages, `rc-flood-level` + 1 full blocks. The node still counts such a
transaction as received, so it doesn't fetch it again; it only doesn't advertise it yet (`handoff.not_relayed` in the
statistics report). A flooded node so keeps fetching and validating, and its RC flood surcharge and the witnesses'
privilege keep working, but it stops fanning out the flood once it relayed about the relay limit of it. The relay
limit doesn't depend on `max-mempool-size`, so a node with `max-mempool-size` 0 relays ordinary bursts too.

The client holds the transactions it said not to relay (`database::relay_or_hold()`): they stay in its pending but
don't count towards the relayed pending, since only this node has them and no producer can include them. Each time a
block makes it reapply pending, it releases held transactions, oldest first, while the relayed pending is within the
relay limit, handing each to the node (`transaction_release_callback`), which advertises them (`handoff.released`)
and refreshes them in its message cache so peers can still fetch them. The node caches a
transaction it holds too, so it doesn't fetch it again, but as not advertised: at its byte bound
(`GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_MAX_BYTES`) the cache drops those before any it advertised, so the held flood
doesn't push out the transactions (and fast-confirms) its peers were told of and still have to fetch. A flooded node so
forwards its backlog about as fast as blocks include what it relayed, and never stops relaying because of transactions
only it has. Held transactions that leave pending first (included, expired, failed, or dropped by the `max-mempool-size` trim
of the reapply) are never released, and neither is one the reapply postponed (out of sync, or past the pending
execution limit) until a later reapply validates it. While a transaction is held, the node keeps its inventory record
past the inventory window (`transaction_inventory::hold()`), so on release it is not advertised back to the peers that
advertised it to us, before or after it was validated (a peer advertising one we already have is marked as having it,
`transaction_inventory::mark_peer_has()`). The client also hands the node each held transaction that left pending
unreleased (`transaction_release_callback` with `released` false, after the reapply that dropped it), and the node
ends its hold (`transaction_inventory::cancel_hold()`): its record then expires with the inventory window, so the held
records follow the held transactions rather than the intake. A hold ends at the latest when the transaction expires or
`GRAPHENE_NET_MAX_TRANSACTION_HOLD_SEC` (600) after it began, whichever is earlier; one released later than that may be
advertised back to the peers that advertised it to us.

The fetch gate is an optional backstop behind that, off by default (`p2p-transaction-fetch-gate-threshold` unset or
0; the statistics report then gives `transaction_fetch_gate.threshold_bytes` and `gated_us` 0). With it off, what
bounds a node's intake is the per-peer windows (`MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER`,
`MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER`), the cap on transactions in flight (`maximum_transactions_in_flight`),
not relaying past the relay limit, so that the node doesn't fan out what it takes in, and `max-mempool-size`, to which
each reapply of pending trims the postponed transactions. Blocks are fetched as always.

An operator who sets a threshold gets a bound on how fast the pending pool grows past it: above it the node requests
only the gated minimum (`MIN_TRANSACTIONS_PER_GATED_FETCH` per `TRANSACTION_FETCH_GATE_RECHECK_MS`) from all its
peers together, and below it requests are bounded by the headroom left. The gate doesn't look inside a transaction,
so fast-confirms and other privileged transactions share that minimum with the rest (the minimum takes each peer's
newest candidates first, see below). A suggested value is twice the relay limit, at most `max-mempool-size` (a gate
above it would engage only on more intake than that between two blocks) and at least one block above the relay
limit, so that it engages after not relaying, and, for the default `rc-flood-relay-percent` and up, after the RC
surcharge too (see the exceptions below). With `max-mempool-size` below the relay limit plus one block the two bounds
conflict and the second one wins, so `max-mempool-size` caps the suggested value only from there up. The relay limit
is `rc-flood-relay-percent` % of (`rc-flood-level` + 1) x `maximum_block_size`: with the defaults (75 and 20)
1,032,192 bytes on 64 KiB blocks, so a threshold of about `2M`, and about 31.5 MiB on 2 MiB blocks, so about `63M`.
The statistics report gives how long the gate was closed (`transaction_fetch_gate.gated_us`).

The node expects a peer's transactions to be of its own mean size, which counts only the transactions of the peer
the chain accepted, each as at most the largest transaction the chain accepts (the voted `maximum_block_size - 256`);
until the peer has one, the mean of all accepted ones. A transaction a peer sends that is larger than that is not
handed to the chain: it counts as a failed item (not fetched again), and the peer is kept. So transactions that fail
validation don't move what the node expects of a peer, nor the headroom its requests use.

How a pass shares what the gate lets through (`take_fetch_turns()`, `fetch_turn_order`): the listed peers take turns,
one transaction each, round after round, in rotation from pass to pass. In a pass that has only the gate's minimum to
give (the gate closed or out of headroom), each round goes first to the peers whose deliveries the chain accepted, the
most accepted first, and the others after them. While a peer with an accepted delivery still has candidates, the
others take at most `GATED_FETCH_TRANSACTIONS_FOR_NEW_PEERS` of a pass's
minimum, so a new peer still gets turns and a chance to deliver, but peers that only advertise can't outnumber those
that deliver. Within the headroom, a peer is asked for another transaction only while the bytes expected of what is
outstanding with it are below `MAX_TRANSACTION_FETCH_HEADROOM_PERCENT_PER_PEER` of the threshold; the minimum is not
bounded by that. A pass that was due a minimum and found nothing to request leaves the next one due at once, so an
idle gated node asks for a newly advertised transaction without waiting `TRANSACTION_FETCH_GATE_RECHECK_MS`.

Order: the minimum takes each peer's newest candidates first, but the transactions one request asks a peer for are in
the order the peer advertised them, so a transaction that depends on one advertised before it is validated after it.
Validated transactions are advertised in the order they were validated, and a peer's held-back inventory goes out
newest batch first (each batch is what one advertise pass had for the peer), every batch in its own order. A flood
held back for a slow peer so doesn't delay a newer batch: the next inventory message starts with it.

As the pool grows, the RC surcharge engages first, not relaying next, and a gate set to the suggested value last, for
every block size, `max-mempool-size` and `rc-flood-level`, with these exceptions:

- `rc-flood-relay-percent` below 100, as its default 75 is, starts not relaying before the surcharge;
- a gate at the suggested value closes before the surcharge when both the relay limit plus one block and the smaller
  of twice the relay limit and `max-mempool-size` are below the pool at which the surcharge engages
  (`rc-flood-level` + 1 full blocks). With the default `rc-flood-level` 20 that is so for an `rc-flood-relay-percent`
  below 50 whatever `max-mempool-size` is (at 50 with a `max-mempool-size` of 21 blocks or more the gate and the
  surcharge engage together), and for an `rc-flood-relay-percent` below 95 with a `max-mempool-size` below 21 blocks.
  With `rc-flood-level` 0 it never is;
- a `p2p-transaction-fetch-gate-threshold` below the relay limit closes the gate before both.

When `max-mempool-size` is below the relay limit (a small `max-mempool-size`, or a high `rc-flood-level`), the
reapply trims the pool below the relay limit and a gate at the suggested value, so they engage only on intake between
two blocks; when it is below the relay limit plus one block, the suggested value is above `max-mempool-size`.

The suggested value with the default `rc-flood-level` 20 and 64 KiB blocks, where the surcharge engages above
1,376,256 bytes of pending, in the order the three engage as the pool grows:

| `rc-flood-relay-percent` | `max-mempool-size` | relay limit (bytes) | suggested threshold (bytes) | order |
|---|---|---|---|---|
| 10 | 0 | 137,625 | 203,161 (above `max-mempool-size`) | not relaying, gate, surcharge |
| 10 | 1M | 137,625 | 275,250 | not relaying, gate, surcharge |
| 10 | 100M | 137,625 | 275,250 | not relaying, gate, surcharge |
| 50 | 0 | 688,128 | 753,664 (above `max-mempool-size`) | not relaying, gate, surcharge |
| 50 | 1M | 688,128 | 1,048,576 | not relaying, gate, surcharge |
| 50 | 100M | 688,128 | 1,376,256 | not relaying, gate and surcharge together |
| 100 | 0 | 1,376,256 | 1,441,792 (above `max-mempool-size`) | surcharge and not relaying, gate |
| 100 | 1M | 1,376,256 | 1,441,792 (above `max-mempool-size`) | surcharge and not relaying, gate |
| 100 | 100M | 1,376,256 | 2,752,512 | surcharge and not relaying, gate |
| 200 | 0 | 2,752,512 | 2,818,048 (above `max-mempool-size`) | surcharge, not relaying, gate |
| 200 | 1M | 2,752,512 | 2,818,048 (above `max-mempool-size`) | surcharge, not relaying, gate |
| 200 | 100M | 2,752,512 | 5,505,024 | surcharge, not relaying, gate |

## Disconnect reasons, ranked

`terminate_inactive_connections_loop()` runs every second and acts in this order:

1. **Breaker override** (stall rule 1): peers kept by the invalid-block circuit breaker are disconnected once our
   head has not advanced for `BREAKER_STALL_OVERRIDE_SEC` (`breaker_stall_override_due()`).
2. **Handshaking connections** (`judge_handshaking_connection()`): past `HANDSHAKE_DEADLINE_SEC`, else an inbound
   connection whose key exchange took `KEY_EXCHANGE_TIMEOUT_SEC` (closed 1 to 2 s after it was accepted), else neither
   side sent anything for `peer_inactivity_timeout`.
3. **Active connections** (`judge_active_connection()`), the first that holds:
   1. inactive: no message from the peer for ten block intervals (disconnected with a reason)
   2. sync items ignored: no progress on requested sync blocks for `active_ignored_request_timeout`
   3. sync item ids ignored: no answer to a sync item id request for `active_ignored_request_timeout`
   4. item request ignored: a requested block or transaction overdue (`requested_items::timed_out()`); a block whose
      bytes are still arriving is overdue only `MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING` timeouts after its request
   5. send stalled, the slow-reader rule: something to send and nothing written for `SEND_STALL_DISCONNECT_SEC`
      (held-back replies and inventory count, since one of them is queued whenever the queue empties)
   6. keepalive (not a disconnect): no message for half the inactivity timeout, so we ask for the time
   7. sync stalled: we need sync blocks from the peer and nothing from it is processed, requested or queued
4. **Closing connections** that didn't close within `PEER_DISCONNECT_TIMEOUT`, counted from the first disconnect
   (a connection closes once: a later disconnect of it does nothing), a connection whose hello we refused once our
   messages to it are written or `REFUSED_HELLO_CLOSE_SEC` after it started closing, and terminated ones that didn't
   finish within `FAILED_TERMINATE_TIMEOUT_SECONDS` (deleted then). When a connection starts closing, the sync blocks
   and items asked of it and a firewall check delegated to it are handed to other peers, and nothing it sends is
   handled any more but its closing message.
5. **Peer expansion** (stall rule 3, starts only while our head is behind), **silent-peer replacement**
   (stall rule 4, only while our head is not behind) and then the **sync restart** (stall rule 2), after the
   disconnects above. Silent-peer replacement drops a peer that for `silent_peer_disconnect_timeout` (30 min) relayed
   us no block and no block or transaction inventory and asked us for no block ids and no items, only where the
   connect loop dials a candidate in its place (we hold no more connections than desired, and as many peers as there
   are candidates) and never below its floor (`SILENT_PEERS_KEPT_AT_LEAST`, or half the desired connections);
   keepalives and addresses don't count, requests do, so a peer syncing from us or downstream of us is kept. Silence
   counts only since our head became current, so the first block after a halt finds no peer silent. Seed and
   add-node targets and peers in `host_limit_exempt_subnets` are never replaced. A replaced silent peer may not take
   a slot again for one window, inbound or outbound.

Other disconnects happen where the cause is seen, not in this loop: the send queue passing its 1 MiB limit (besides
the one message it may hold outside the limit) closes the connection at once; withholding strikes (`MAX_UNAVAILABLE_ITEM_STRIKES` item_not_available answers for advertised
items another peer then delivered; late or slow block copies are no strike; behind its breaker), invalid blocks and blocks whose body
doesn't match their header (each behind its breaker; a live block copy with a wrong body that is not above our head
only demotes its sender as a block source and is fetched again elsewhere, as the sender may hold it on a side branch
it hasn't validated), a sync block the client refused for its producer (`block_handling_result::refused_producer`: the
block can't be valid on the branch it is on, checked against the state where the branch leaves the chain,
`hive::chain::fork_block_checker`: no key is recovered from its signature, it names a witness the branch doesn't have,
its slot is not after its parent's, or in the branch's first two schedule groups its slot is another witness's; a
witness the branch doesn't have but that an operation of the branch changing a signing key names is kept unchecked instead), which
ends the connection of the peer that delivered it (behind the invalid-block breaker) and bans that peer, its node key
and the endpoint it listens at, from a slot, dialed or dialing us, for `REFUSED_PRODUCER_PEER_BAN_SEC`, kept in memory
only, so a restart lifts it (a live copy of such a block is no strike: honest peers relay blocks of other branches
unchecked; a block that only fails a rule that depends on the state, a key not found or not known (changed on the
branch under an authority that may have changed there, or by a block whose key changes are too many to read), its size
past the maximum in force for it as far as it is known, the share of the most voted witnesses or the order of a
schedule group past the first two, is kept unchecked, `block_handling_result::kept_unchecked`, and bans no one; past
`MAX_REFUSED_LIVE_BLOCKS_PER_PEER` live blocks of one peer refused, or past `MAX_UNCHECKED_BLOCKS_PER_PEER` of its live
and sync blocks kept unchecked, within `REFUSED_LIVE_BLOCKS_WINDOW_SEC`, its live blocks that don't build on our head
are ignored until the window ends, and past the latter its sync blocks that don't build on our head too, as ones that
came too late to link, without a strike), unrequested items, oversized inventory or requests, and the
per-host limit at hello. A sync message (fetch_blockchain_item_ids, blockchain_item_ids_inventory) of an item type
other than blocks, or holding more ids than `MAX_BLOCKCHAIN_SYNOPSIS_IDS` or `MAX_BLOCK_IDS_PER_INVENTORY`, ends the
connection before any of its ids is looked up, and so does a reply that would take the ids kept to fetch from the peer
over `MAX_BLOCK_IDS_TO_GET_PER_PEER`. A synopsis of more than `LONG_BLOCKCHAIN_SYNOPSIS_IDS` ids (honest nodes send at
most 34) is counted against its sender for `LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC`: past
`MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES` counted it is left unanswered and the sender is demoted as a block source,
past `MAX_LONG_BLOCKCHAIN_SYNOPSES` the connection ends.

Inbound connections are admitted at accept (`node_impl::get_inbound_connection_refusal()`). Those that hold no slot,
those handshaking and those whose hello we didn't accept that are closing, until their socket is closed, are bounded
per host (`MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST`, unless `maximum_connections_per_host` is 0 or the address is in
`host_limit_exempt_subnets`) and then node-wide (`MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS`), which counts and bounds
the exempt addresses as any other. One past the per-host bound is closed at once. That bound counts an IPv6
/64 (`IPV6_HANDSHAKING_HOST_PREFIX_LENGTH`) as one host, not the /48 of the per-host limit, so nodes in one provider
/48 that redial us at once are taken on; a host already holding the per-host limit of accepted connections has one
handshaking at a time, its /48 counted. Past the node-wide bound,
one of those held that sent no hello is closed for it (`select_handshaking_connection_to_close()`): the oldest of the
network group (IPv4 /16, IPv6 /32, `connection_network_group_of()`) that holds the most of them. Key exchange and time
or address requests don't count, a hello does: the new connection is closed at once only when every one held sent its
hello. A failed accept (out of file descriptors, say) is retried after `ACCEPT_FAILURE_PAUSE_MS`, and logged at most
once every `ACCEPT_FAILURE_LOG_INTERVAL_SEC` with the failures since; a successful one is followed by the next at once.

Some messages are checked before they are decoded (`node_impl::on_message()`): a hello or legacy hello is rejected
undecoded (invalid_hello_message) when `find_hello_payload_problem()` finds it over `MAXIMUM_HELLO_MESSAGE_SIZE`,
with more than `MAXIMUM_HELLO_USER_DATA_ENTRIES` user_data entries, a user_data value that isn't a scalar, or a
string declaring more bytes than follow; a hello after the first ends the connection undecoded, except the legacy
hello a peer sends after its new one, which is ignored. Of a closing_connection_message only the reason (cut to
`MAXIMUM_CLOSING_REASON_LENGTH`) and the error flag are read; the exception after them is skipped. An address or
connection_rejected message whose leading count is larger than its payload could hold ends the connection like a
payload that doesn't decode, and a get_current_connections_reply_message, which this node never asks for, is
ignored undecoded.

The first three stall rules share a 60 s interval but don't overlap: the breaker override only drops peers flagged by
the breaker; the sync restart only asks the peers we keep; peer expansion, on by default (`peer_expansion_timeout`
90 s, 0 disables it), has a window that must be longer than the restart's so the restart is tried first, and it disconnects no peer we had unless a peer it
dialed delivers blocks while none we had does. Silent-peer replacement and peer expansion split on the same 60 s head age
(`HEAD_BEHIND_SEC`), so at most one of them starts at a time.

A node is known by its key (`private_key` in node_config.json or `p2p-parameters`), which the hello's signature
proves, so each node needs a key of its own. A hello with our own key and our own node id comes from ourselves and is
rejected as `connected_to_self`; the dialer then remembers the endpoint it dialed as its own and drops it from its
peer database, but only if the hello it received on that connection also carried its key and node id. A hello with
our key and another node id comes from another node that shares our key (a copied data directory, or the same
`private_key` given to both): it is refused with a rejection any dialer counts as a failed attempt, its endpoint is
not taken for ours, and a warning that each node needs its own key is logged at most once every
`GRAPHENE_NET_SHARED_NODE_KEY_WARNING_INTERVAL_SEC` (600 s). A node whose node_config.json holds no key generates one at start. A
hello with the key of a node we hold a connection to, active or handshaking, is rejected as `already_connected` (of
two connections between the same nodes, the node ids order which end rejects, `rejects_duplicate_hello()`). The node
id a hello carries in its user_data is drawn at each start and is not signed: it names the node in logs and API data,
and no connection is refused for it, except a hello naming the zero id. The allowed-peers list, a debugging aid set
through `network_node_api.set_allowed_peers` and empty unless set, still matches node ids: while it is not empty, a
hello whose node id it does not list is rejected as `blocked`, and one it lists passes whatever its key. A peer's
fast-confirms are counted against its share of the chain's fast-confirm lane by its key, not by the node id its hello
names.

The connect loop doesn't dial an address whose node is connected: the node key that answers our hello at each address
we dial is remembered (for as many addresses as the peer database holds), and while that node is connected, active or
handshaking, over another address, the address is skipped. So a node reachable over IPv4 and IPv6 is dialed at its
other address at most once while it stays connected, instead of every `peer_connection_retry_timeout` (an
already_connected rejection is no failure and grows no backoff); once its connection is gone the address is dialed as
before.

## The peer database

`peer_database` holds at most `MAX_PEERDB_SIZE` records (1000), in memory as in `peers.json`; the bound holds as each
record is stored (`update_entry()`). A record is verified while it holds a `last_verified_time`: a connection we dialed
to its endpoint completed the hello exchange. A key exchange alone (`number_of_successful_connection_attempts` counts
those) verifies nothing, nor does a completed handshake on a connection the peer opened. While such a connection is
active and held for `verified_peer_refresh_interval` (`PEERDB_VERIFIED_REFRESH_INTERVAL_SEC`, an hour) the time is set
again once it is that old (checked every `FETCH_UPDATED_PEER_LISTS_INTERVAL_MINUTES`, 15, or every
`verified_peer_refresh_interval` when that is shorter, addresses still asked for every 15 minutes), and the failed
dials are cleared; nothing else clears them. At shutdown, and when the connection closes without a failure, the time
is set again and the failed dials are kept, as on a completed hello. After
`PEERDB_VERIFIED_MAX_FAILED_DIALS` (10) failed dials in a row (`number_of_failed_dials_since_verified`: refused,
rejected, closed before the hello exchange completed, or closed for a failure after it: invalid blocks, a fork we can't
switch to, silence, an unexpected drop) or `PEERDB_VERIFIED_LIFETIME_SEC` (14 days) without a success the record is
unverified again. An `already_connected` rejection is no failed dial, nor a `connected_to_self` one of a dial that
reached this node itself (its hello carries our key and node id); from any other peer it is one. Each record keeps
`last_learned_time`, when this node last learned of the endpoint by its own clock (when it was first stored, or its
`last_seen_time` advanced on an address message from a peer outside the network, IPv4 /16 or IPv6 /32, of its source),
and its `source`, the
address of the peer that gave it to us in an address message or connected to us from it, as first stored. A new
endpoint past the bound takes the place of the unverified record learned least recently, then of the verified one
verified least recently (the `last_seen_time` a peer gives orders nothing; it is never later than now, a time that lies
ahead being stored, and loaded from the file, as now). `PEERDB_RESERVED_UNVERIFIED_SLOTS` (250) places are kept for
unverified records: a new unverified endpoint takes a verified place while fewer unverified ones are held, else an
unverified place only, and a new verified one takes an unverified place only while more are held. No endpoint we hold a
connection to (active, handshaking or closing) or the operator configured (seed, add-node) is evicted, and such an
endpoint, new, takes the place of any record the guard doesn't keep, so a seed that is down at start is kept and
redialed; with no place the new endpoint is not stored.

Of the unverified records, at most `MAX_PEERDB_RECORDS_PER_SOURCE` (100) have a source in one group, an IPv4 /24 or an
IPv6 /48, and at most `MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK` (200) in one network, an IPv4 /16 or an IPv6 /32; a new
one past either takes the place of the group's (network's) record learned least recently that the guard doesn't keep,
or is not stored. Records from a peer exempt from the per-host limit (`host_limit_exempt_subnets`, loopback by default)
have its address as their source like any other: behind a proxy that rewrites source addresses (docker-proxy,
rootless Docker) the addresses all inbound peers give share the proxy's group, however the proxy is exempted (publishing
the port without the proxy keeps the peers' own addresses). Only the endpoints the operator configured (seeds,
add-node), the addresses a connection we dialed to one of them gives us, and those we came to know ourselves have no
source and no share, so a node bootstrapping from one seed keeps all the seed gives it. The endpoint index is
keyed with `p2p_endpoint_hash` (SipHash under the per-process key of `p2p_item_hash`); it is only searched, never
walked.

A `peers.json` with more records than the bound, as an older build may have written, is loaded down to it: the verified
records first, then those we dialed (`last_connection_attempt_time`), then those learned most recently, each source
group and network at most its share. A record with no `last_learned_time`, as 1.28.8 and 1.28.9-rc2 write it, or one
that lies ahead, counts as learned at the earlier of its `last_seen_time` and `last_connection_attempt_time` that does
not lie ahead, or at the oldest time with neither (`1970-01-01T00:00:01`: the epoch reads as no time learned, so it
would be replaced at the next load), so it loads after the records learned at a past time and is the first unverified
one evicted; it holds no `last_verified_time` and loads unverified. One larger than
`MAXIMUM_PEERDB_FILE_READ_SIZE` is not parsed.

From an address message at most `MAX_ADDRESSES_PER_MESSAGE` addresses are taken (1000, a full peer database: released
nodes answer an address request with their active connections, at most `maximum_number_of_connections`, 200 by
default), and at most `MAX_ADDRESSES_PER_PEER_PER_MINUTE` from one connection in a minute; the rest is ignored and the
connection kept.

Which endpoints a peer may give us is decided in one place, `accepts_exchanged_address()`, for the addresses of an
address message, the endpoint an inbound peer's hello says it listens at, the endpoint of either kind of firewall check,
and the records loaded from `peers.json` (judged as if given by a node at their own address). IPv4-mapped forms are
judged as the IPv4 address. Never port 0, an unspecified, multicast, `0.0.0.0/8`, `100.64.0.0/10` or `240.0.0.0/4`
address, an IPv4-compatible one (`::a.b.c.d`), nor a NAT64, 6to4, Teredo or ISATAP address leading to a loopback or
private IPv4 address; a loopback address only from a loopback peer, a private or link-local one only from a private or
link-local peer. An inbound peer's record is kept under the endpoint it claims only when that is at the address it
connected from; otherwise the connection has no record, and a rejection, a close or a completed handshake on it changes
none. A rejection changes the peer database and our own addresses only on a connection we dialed. A completed
handshake clears the record's failure count and `last_failed_time`. A dial that ends in `connected_to_self` makes both
the endpoint dialed and the one the socket reports our own, which erases their records.

## Firewall checks

A peer whose hello we accepted, and which named a non-zero node id (a hello naming the zero id is rejected), may ask
us to have it checked (we forward that to another peer) or to dial a node for it. Such a test dial is no connection of
ours: it is in none of the connection lists, counts toward no limit, leaves no record, is closed after the key
exchange, and its messages are not acted on. There is one at a time for each peer asking and `MAX_FIREWALL_CHECK_DIALS`
at a time in all; a request over that, or for an endpoint we don't take from that peer, is answered `unable_to_check`.
A dial still unfinished `FIREWALL_CHECK_DIAL_TIMEOUT_SEC` after it started is closed and answered `unable_to_connect`.

The answer to our own check names the endpoint the checking node dialed. It is announced in our hello only when it is
at our listening port and at an address we announce (no loopback, unspecified, multicast or IPv4-mapped form), and
either a local address of one of our connections or named by `OWN_ENDPOINT_REPORTS_REQUIRED` peers (among the latest
answers of `MAX_OWN_ENDPOINT_REPORTS` peers); until then we announce a connection's local address and ask again on the
next connection that accepts our hello.

A record's `last_error`, and a connection's closing reason, keep the text of the error cut to
`MAXIMUM_PEER_ERROR_TEXT_LENGTH` bytes and its name, `what()` and log context strings cut to
`MAXIMUM_PEER_ERROR_FIELD_LENGTH` bytes (`bounded_peer_error()`); a rejection reason is cut to
`MAXIMUM_REJECTION_REASON_LENGTH` before it is logged or recorded, a closing reason to `MAXIMUM_CLOSING_REASON_LENGTH`
when it is read. A record written by an older build is cut the same way when it is loaded. A `peers.json` larger than
`MAXIMUM_PEERDB_FILE_READ_SIZE` is not parsed: the node starts with an empty database and warns. A record takes about
8 KB in the file when every byte of its error's text and `what()` needs escaping, and under 16 KB with every string of
the error at its limit, so the file this build writes stays within `MAXIMUM_PEERDB_FILE_SIZE`. The write runs on the p2p thread; the worst
case measured (`peer_database_tests/full_database_of_largest_records_is_written_within_the_file_limit`, 1000 records of
7.7 KB, a Release build) took 210 ms.

## Peer expansion and the per-host cap

A node that is behind, with none of its peers delivering it blocks, holds its slots while nobody serves it, and the
connect loop dials nobody while they are full. Peer expansion (`peer_expansion_timeout`) adds peers for that instead
of dropping them. With `peer_expansion_timeout` N seconds (default 90):

1. **When it starts:** our head is behind, older than `HEAD_BEHIND_SEC` (60 s), and no peer has delivered
   a block that we pushed onto our chain for N s, counted from when we fell behind, and not while blocks we handed the
   chain wait on it. A head claimed in a hello, offered block ids, advertised blocks and requests count for nothing.
2. **The trial:** every current peer is kept, and the node dials up to `PEER_EXPANSION_EXTRA_CONNECTIONS` (4) extra
   peers past those it holds (and past `desired_number_of_connections`), never past `maximum_number_of_connections`.
   The connect loop prefers candidates on hosts it holds no connection to; the per-host cap (relaxed or hard, as
   `relax_per_host_limit` says) and the reserved address family share hold as for any dial, and peers dialing us are
   limited before hello as always. It is logged once (a warning with the candidates it has to dial). The extra peers
   get N s to deliver a block. Only the peers the node dials count as taken up for the trial: a peer that dials us
   meanwhile is neither an extra nor an original peer, and decides nothing.
3. **The outcome:**
   * an original peer, or one that dialed us meanwhile, delivers: the trial ends and every peer is kept, the extra
     ones too;
   * otherwise an extra peer delivers: it is kept, and for each extra peer that delivered, one original peer that
     delivered no block since we were starved of them is closed at most, the longest idle first, never below the
     desired connection count ("You gave me nothing I could use while I was behind, and a peer I dialed did"). Never
     closed: a peer we wait for sync blocks from (left to the request timeouts), a peer syncing from us, a peer that
     advertised a block pushed during the trial (before or after we had it), and seed and add-node targets and peers in
     `host_limit_exempt_subnets`;
   * none delivers: the extra peers that delivered nothing are closed ("I took you up to find blocks, and you gave me
     none"), the longest idle first and only down to the desired connection count, so some stay when the node held
     fewer than desired before the trial; every original peer is kept: no net loss.

   A peer closed at the end of a trial is closed as no error: it may connect again at once, and its peer database
   record counts no failed attempt.
4. **Cooldown:** the next trial starts no sooner than N s after the previous one ended, so a halted chain costs one
   trial and one log line per 2N s. A node in sync never expands.

0 disables it.

A live check on loopback showed no node losing a peer that delivered it
blocks: behind with a serving candidate, it dialed the candidate after 90 s, synced and closed only peers that had
delivered nothing, down to the desired number; on a halted chain it kept every peer and expanded once per 180 s; in
sync it never expanded. It replaced the
drop-based idle replacement (`idle_peer_disconnect_timeout`), which is gone. A config that sets
`idle_peer_disconnect_timeout` in `p2p-parameters` (e.g. `{"idle_peer_disconnect_timeout":0}`) still starts: the node
ignores it, and logs a warning naming it, as it does for any `p2p-parameters` key it doesn't know. Remove it to
silence the warning.

The per-host cap (`maximum_connections_per_host`, default 2) limits the connections held to one IPv4 address or IPv6
/48 (`IPV6_HOST_PREFIX_LENGTH`). Whether it gives way is the explicit switch `relax_per_host_limit` (`p2p-relax-per-host-limit`):

* relaxed (the default): `host_limit_relax_delay` seconds after start, the cap gives way one step at a time to peers
  we dial while peers on other hosts can't fill the desired connections, and to peers dialing us while we hold fewer
  than desired (the expansion target while a peer expansion runs), up to their host's even share and half of those
  connections at most. A connection past the cap gives way to a peer on a new host: while the node holds its desired
  connections, it dials one candidate under the cap past them (past `maximum_number_of_connections` by that one when
  the maximum is no higher), and once that connection is active it closes the newest connection of the host holding
  the most past the cap, with a warning. Only that dial closes one: a peer dialing us takes no slot from it.
* hard: the cap holds whatever it costs.

Network groups (`connection_network_group_of()`: an IPv4 /16, an IPv6 /32, the blocks a provider is normally given)
limit connections beyond the host, while the per-host cap is not 0:

* outbound: the connect loop holds at most `MAXIMUM_OUTBOUND_CONNECTIONS_PER_GROUP` (2) connections it dialed to one
  group while candidates in groups holding fewer can take a slot; once none can, each group holding the fewest gets
  one more at a time, so with one group available every slot can be filled from it;
* inbound: a hello from a peer dialing us is rejected with `too_many_connections_from_host` ("nodes on your network")
  when its group holds `MAXIMUM_GROUP_SHARE_PERCENT` (25 %) of `maximum_number_of_connections`, rounded up, of the
  inbound connections whose hello we accepted (50 of the default 200; the connections we dialed don't count), and a
  connection from such a group is closed at accept. With `relax_per_host_limit` set, the share gives way when the
  connections held and the peer database's candidates span fewer groups than it takes to fill
  `maximum_number_of_connections` under it: a group may then hold `maximum_number_of_connections` divided by the
  groups there are, rounded up (`get_relaxed_connections_per_group()`), so a testnet or a private network in one /16
  takes inbound peers up to its maximum.

Addresses in `host_limit_exempt_subnets` and loopback are outside both and don't count. An exempt address is exempt
from these per-host and per-group limits only: the node-wide limits (`maximum_number_of_connections`, the inbound
connections handshaking at once) count and bound it as any other address. Seed and add-node targets are
not refused by either when the node dials them, and aren't counted in the network groups, but a connection to one
counts toward its host's per-host cap, so other nodes on a seed's host get one connection fewer under it (with the
default cap of 2, one besides the seed). List the host in `p2p-host-limit-exempt` to take its peers past the cap.
The inbound share of 50 leaves a node at the default 200 connections room for the peers of the large hosting
providers: one provider block reaches it only on a node that accepted over 50 of its peers, more than most nodes hold
altogether (20 dialed plus the peers dialing in), and a dual-stack peer refused over one family still reaches it over the other.

The reserved address family share (`reserved_address_family_percent`) counts the connections the node dialed only;
past it, candidates of either family are dialed in the peer database's order, with no preference for one. A dial that
fails because our previous connection to the peer still holds the address pair (`Cannot assign requested address`)
counts as no failure. The pair is often held only while our own connection to the peer is still closing, so the peer
is redialed after `LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC` (2 s), up to `LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES` (3) times in
a row; once those find the pair still in use, it is left alone for `LOCAL_ENDPOINT_IN_USE_RETRY_SEC` (60 s) at a time
instead of redialed every pass. A dial to it that connects or fails otherwise, or 60 s without such a failure after its
hold ended, starts the short retries over.

Setting `maximum_connections_per_host` (option or `p2p-parameters`) without `relax_per_host_limit` makes the cap
hard, as before the switch existed; set both to get a relaxed cap of another size.

For operators running several nodes behind one address (one machine, a NAT or a shared /48): other nodes count them
as one host, so with the default cap at most two of them connect to any one outside node while that node's other
hosts fill its slots. Nodes of one operator that should connect to each other freely list each other's addresses in
`p2p-host-limit-exempt` (loopback is exempt by default) or are dialed as seeds or add-node targets, which the cap
doesn't refuse. A node behind a proxy that rewrites inbound source addresses (docker-proxy, rootless Docker) sees every
inbound peer on the proxy's host and must exempt the proxy's address (`p2p-host-limit-exempt`, or
`host_limit_exempt_subnets` in `p2p-parameters`) or set the cap to 0. Either way, every peer behind the proxy shares
the node-wide bound on inbound connections handshaking at once (`MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS`). Until it does, the node refuses the hellos of
inbound peers past the cap and closes inbound connections past it to make room for peers it dials on other hosts;
while most inbound peers come from one host, the warning that reports either names that host and both settings.

## Operator options

| hived option | `node_configuration` field (`p2p-parameters`) | Default | Unit | Meaning |
|---|---|---|---|---|
| `p2p-endpoint` | `listen_endpoint` | none | address | where to accept connections |
| `p2p-max-connections` | `maximum_number_of_connections` | 200 | connections | refuse inbound connections past it |
| - | `desired_number_of_connections` | 20 | connections | dial until this many |
| `p2p-seed-node` | - | built-in list | address | peers to dial at start; dialing them is not limited by the per-host cap, but they count toward their host's |
| `p2p-max-connections-per-host` | `maximum_connections_per_host` | 2 | connections | per-host cap; 0 for none, and no network group limits |
| `p2p-relax-per-host-limit` | `relax_per_host_limit` | true (false when the cap is set without it) | bool | whether the cap gives way |
| `p2p-host-limit-exempt` | `host_limit_exempt_subnets` | loopback | subnets | not limited by the per-host cap or the network groups; still counted by the node-wide limits |
| - | `host_limit_relax_delay` | 60 | s | the cap stays hard this long after start |
| - | `reserved_address_family_percent` | 25 | % of desired | share kept for each address family, counting outbound connections |
| - | `peer_connection_retry_timeout` | 30 | s | redial backoff base |
| - | `peer_inactivity_timeout` | 5 | s | handshake inactivity |
| - | `peer_expansion_timeout` | 90 | s | peer expansion, N s: 1. starts when behind (60 s) and no peer delivered a block for N; 2. keeps every peer and dials up to 4 extra, preferring new hosts, for N; 3. an old peer delivers: keep them all; else a dialed peer delivers: close one old peer that delivered nothing per dialed one that did, down to desired at most; none: close the extras; 4. next trial N after; 0 = off |
| - | `silent_peer_disconnect_timeout` | 1800 | s | silent-peer replacement window; 0 = off |
| - | `verified_peer_refresh_interval` | 3600 | s | how long an outbound connection is held before its peer database record is verified again and its failed dials cleared; 1 to 604800 (half the verified lifetime) |
| - | `active_ignored_request_timeout_microseconds` | 6,000,000 | us | request timeout |
| `p2p-transaction-flush-delay-us` | `transaction_flush_delay_microseconds` | 1000 | us | how long transaction traffic waits to share a write |
| `p2p-fetch-items-minimum-interval-us` | `fetch_items_minimum_interval_microseconds` | 5000 | us | minimum time between transaction-triggered fetch passes |
| `p2p-max-transactions-in-flight` | `maximum_transactions_in_flight` | 10000 | transactions | safety cap on transactions awaiting validation; stops fetching, never reading |
| - | `maximum_number_of_blocks_to_handle_at_one_time` | 200 | blocks | sync blocks in processing |
| - | `maximum_number_of_sync_blocks_to_prefetch` | 20000 | blocks | sync prefetch |
| - | `maximum_blocks_per_peer_during_syncing` | 200 | blocks | one sync request; ours stay within `MAX_BLOCKS_PER_FETCH_REQUEST` (200) |
| - | `peer_advertising_disabled` | false | bool | don't share peer addresses |
| - | `accept_incoming_connections`, `wait_if_endpoint_is_busy`, `private_key` | true, true, generated | - | listening and node identity |
| `p2p-transaction-fetch-gate-threshold` | - | 0 (off) | bytes | the fetch gate closes above it; 0 = off; suggested value: see "Relaying and the fetch gate" |

`node_config.json` in the p2p data directory keeps the node's key and the values the operator set: the listening
settings set through the node's API (`p2p-endpoint` sets them at each start) and any field written into the file by
hand. It is read at start, before `p2p-parameters`, whose values apply to the run they are given for and are not
saved. Every other field takes the default of the build that runs, so a changed default reaches a node that did not set
the field. A file is written with `"operator_set_values_only": true`; one without it, as 1.28.8, 1.28.9-rc2 and earlier
builds wrote it with their whole configuration, is read with the values equal to those builds' defaults taken as
defaults, and is rewritten in the new form at start. A `maximum_connections_per_host` set in the file without
`relax_per_host_limit` makes the cap hard, as in `p2p-parameters`.

## Pending measurement: the flush delay

`transaction_flush_delay_microseconds` (1 ms) and `fetch_items_minimum_interval_microseconds` (5 ms) together add
about 6 ms per hop at low load, where batching gains nothing. The A/B that decides the flush delay's default (1 ms
against 0 at mainnet-like load, n=2, mixed versions, r200 and a low-load layout, measuring per-hop relay latency) is
pending a live run on the p2p_load harness; until it is recorded here the default stays 1 ms.

## Limits

Basis: **derived** from other constants (change those instead); **measured** from a recorded measurement;
**reasoned** in its comment, not measured; **unvalidated**, a guess nobody has measured or argued from data yet;
**inherited/reasoned**, a graphene-era value kept as it was; **n/a** for identifiers and log rates. Values are shown
without the `GRAPHENE_NET_` prefix inside expressions. The unvalidated values are candidates for the next live check.

#### Protocol versions

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_PROTOCOL_VERSION` | `107` | - | protocol version we announce | n/a |
| `GRAPHENE_NET_PROTOCOL_COMPRESSED_BLOCKS_VERSION` | `107` | - | first version with compressed blocks | n/a |
| `GRAPHENE_NET_PROTOCOL_ADVERTISE_BLOCKS_BY_BLOCK_ID_VERSION` | `107` | - | first version advertising blocks by id | n/a |
| `GRAPHENE_NET_PROTOCOL_FIREWALL_CHECK_VERSION` | `106` | - | first version with the firewall check | n/a |
| `GRAPHENE_NET_MINIMUM_PROTOCOL_VERSION` | `106` | - | oldest peer version accepted | n/a |
| `GRAPHENE_NET_HELLO_DEFERS_TRANSACTION_REPLIES` | `"defers_transaction_replies"` | hello key | peer queues replies as its queue drains; enables our byte window | n/a |
| `GRAPHENE_NET_HELLO_UNDERSTANDS_ITEM_BUSY` | `"understands_item_busy"` | hello key | peer understands item_busy_message | n/a |
| `GRAPHENE_NET_HELLO_KEEPS_TRANSACTIONS_BY_TIME` | `"keeps_transactions_by_time"` | hello key | peer's transaction cache keeps items for a fixed time; only such a peer is struck for transactions | n/a |
| `ENABLE_P2P_DEBUGGING_API` | `1` | flag | debugging code for tests | n/a |
| `MAX_MESSAGE_SIZE` | `(1024*1024*2 + 20)` | bytes | largest message read | inherited/reasoned |

#### Connection admission

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_TEST_SEED_IP` | `"104.236.44.210"` | address | unused | n/a |
| `GRAPHENE_NET_TEST_P2P_PORT` | `1700` | port | testnet default port | n/a |
| `GRAPHENE_NET_DEFAULT_P2P_PORT` | `1776` | port | default port | n/a |
| `GRAPHENE_NET_DEFAULT_DESIRED_CONNECTIONS` | `20` | connections | default desired_number_of_connections | inherited/reasoned |
| `GRAPHENE_NET_DEFAULT_MAX_CONNECTIONS` | `200` | connections | default maximum_number_of_connections | inherited/reasoned |
| `GRAPHENE_NET_DEFAULT_PEER_CONNECTION_RETRY_TIME` | `30` | s | default peer_connection_retry_timeout | inherited/reasoned |
| `GRAPHENE_NET_MAX_PEERDB_SIZE` | `1000` | records | peer database size, in memory and in peers.json, held as each record is stored; also bounds the node keys remembered per dialed address | inherited/reasoned |
| `GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE` | `100` | records | unverified records from one source group (IPv4 /24, IPv6 /48) | reasoned |
| `GRAPHENE_NET_MAX_PEERDB_RECORDS_PER_SOURCE_NETWORK` | `200` | records | unverified records from one source network (IPv4 /16, IPv6 /32) | reasoned: a fifth of the database |
| `GRAPHENE_NET_IPV6_SOURCE_NETWORK_PREFIX_LENGTH` | `32` | bits | IPv6 prefix counted as one source network | reasoned: a provider's block |
| `GRAPHENE_NET_PEERDB_RESERVED_UNVERIFIED_SLOTS` | `(MAX_PEERDB_SIZE / 4)` | records | places verified records don't take from unverified ones | reasoned: a quarter of the database |
| `GRAPHENE_NET_PEERDB_VERIFIED_MAX_FAILED_DIALS` | `10` | dials | failed dials in a row (a close for a failure after the hello counting as one) after which a record is unverified | reasoned: longer than a restart |
| `GRAPHENE_NET_PEERDB_VERIFIED_LIFETIME_SEC` | `(14 * 24 * 60 * 60)` | seconds | how long a record stays verified without a success | reasoned: two weeks |
| `GRAPHENE_NET_PEERDB_VERIFIED_REFRESH_INTERVAL_SEC` | `(60 * 60)` | seconds | default `verified_peer_refresh_interval`: how long an active outbound connection is held, and its time verified old, before it is set again, its failed dials cleared | reasoned: well below the lifetime |
| `GRAPHENE_NET_FETCH_UPDATED_PEER_LISTS_INTERVAL_MINUTES` | `15` | min | address request interval | inherited/reasoned |
| `GRAPHENE_NET_FIREWALL_CHECK_MESSAGE_INTERVAL_MINUTES` | `5` | min | firewall check interval | inherited/reasoned |
| `GRAPHENE_NET_MAX_FIREWALL_CHECK_DIALS` | `4` | dials | test dials for firewall checks at a time, one per peer asking | reasoned |
| `GRAPHENE_NET_FIREWALL_CHECK_DIAL_TIMEOUT_SEC` | `3` | s | a test dial unfinished by then is closed | reasoned |
| `GRAPHENE_NET_OWN_ENDPOINT_REPORTS_REQUIRED` | `2` | peers | naming an endpoint before we announce it as ours | reasoned |
| `GRAPHENE_NET_MAX_OWN_ENDPOINT_REPORTS` | `8` | answers | latest answers to our own checks remembered | reasoned |
| `GRAPHENE_NET_PORT_WAIT_DELAY_SECONDS` | `5` | s | wait for a busy listen port | inherited/reasoned |
| `GRAPHENE_NET_MAXIMUM_PEER_ERROR_TEXT_LENGTH` | `1024` | bytes | text of an error kept in a peer record or as a closing reason | reasoned |
| `GRAPHENE_NET_MAXIMUM_PEER_ERROR_FIELD_LENGTH` | `128` | bytes | name, what() and log context strings of such an error | reasoned |
| `GRAPHENE_NET_MAXIMUM_REJECTION_REASON_LENGTH` | `MAXIMUM_CLOSING_REASON_LENGTH` | bytes | rejection reason logged and recorded | derived: GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH |
| `GRAPHENE_NET_MAXIMUM_PEERDB_FILE_SIZE` | `(MAX_PEERDB_SIZE * 16 * 1024)` | bytes | the most peers.json this build writes takes | derived: 16 KB a record |
| `GRAPHENE_NET_MAXIMUM_PEERDB_FILE_READ_SIZE` | `(4 * MAXIMUM_PEERDB_FILE_SIZE)` | bytes | larger peers.json is not parsed; a smaller one is loaded down to MAX_PEERDB_SIZE records | reasoned |
| `GRAPHENE_NET_MAX_ADDRESSES_PER_MESSAGE` | `MAX_PEERDB_SIZE` | addresses | taken from one address message | derived: a full peer database |
| `GRAPHENE_NET_MAX_ADDRESSES_PER_PEER_PER_MINUTE` | `(2 * MAX_ADDRESSES_PER_MESSAGE)` | addresses | taken from one connection in a minute | derived: two full messages |
| `GRAPHENE_NET_CONNECT_LOOP_MINIMUM_INTERVAL_MS` | `1000` | ms | bounds how often the connect loop runs on triggers | reasoned |
| `GRAPHENE_NET_CONNECT_LOOP_MAXIMUM_WAIT_SEC` | `10` | s | connect loop runs at least this often | reasoned |
| `GRAPHENE_NET_ROUTE_PROBE_CACHE_SEC` | `60` | s | route lookup cache | inherited/reasoned |
| `GRAPHENE_NET_PEER_HANDSHAKE_INACTIVITY_TIMEOUT` | `5` | s | default peer_inactivity_timeout (handshake) | inherited/reasoned |
| `GRAPHENE_NET_HANDSHAKE_DEADLINE_SEC` | `15` | s | handshake must finish within it | reasoned |
| `GRAPHENE_NET_KEY_EXCHANGE_TIMEOUT_SEC` | `1` | s | inbound key exchange must finish within it (checked once a second) | reasoned |
| `GRAPHENE_NET_MAXIMUM_HANDSHAKING_INBOUND_CONNECTIONS` | `32` | connections | inbound connections before hello (closing ones too), node-wide; past it the oldest without a hello of the largest network group gives way | unvalidated |
| `GRAPHENE_NET_MAXIMUM_HANDSHAKING_CONNECTIONS_PER_HOST` | `2` | connections | the same, per host (an IPv6 /64), not for exempt addresses; past it the new one is closed | unvalidated |
| `GRAPHENE_NET_IPV6_HANDSHAKING_HOST_PREFIX_LENGTH` | `64` | bits | IPv6 prefix counted as one host by the handshaking per-host bound | reasoned |
| `GRAPHENE_NET_REFUSED_HANDSHAKE_WARNING_INTERVAL_SEC` | `60` | s | log rate | n/a |
| `GRAPHENE_NET_ACCEPT_FAILURE_PAUSE_MS` | `100` | ms | wait after a failed accept (over 10 ms, which fc::usleep only yields for) | reasoned |
| `GRAPHENE_NET_ACCEPT_FAILURE_LOG_INTERVAL_SEC` | `60` | s | log rate | n/a |
| `GRAPHENE_NET_MAXIMUM_HANDSHAKE_MESSAGE_SIZE` | `(64 * 1024)` | bytes | largest message before hello | reasoned |
| `GRAPHENE_NET_MAXIMUM_HELLO_MESSAGE_SIZE` | `(8 * 1024)` | bytes | largest hello or legacy hello decoded | reasoned |
| `GRAPHENE_NET_MAXIMUM_HELLO_USER_DATA_ENTRIES` | `64` | entries | most hello user_data entries decoded (scalar values only) | reasoned |
| `GRAPHENE_NET_MAXIMUM_CLOSING_REASON_LENGTH` | `512` | bytes | closing reason kept and logged; its exception is not decoded | reasoned |
| `GRAPHENE_NET_HANDSHAKE_BUFFER_SIZE` | `(2 * 1024)` | bytes | buffers before hello | measured: heap per handshaking connection about 62 KB against 211-232 KB with the full buffers |
| `GRAPHENE_NET_CONNECTION_BUFFER_SIZE` | `(64 * 1024)` | bytes | buffers after hello | reasoned |
| `GRAPHENE_NET_READ_LOOP_YIELD_MAX_WAIT_MS` | `10` | ms | longest a read loop waits for the task it posts when it yields (every 256 messages); fc runs that task in posting order, so this only bounds a scheduler that would apply its lowest priority | reasoned |
| `GRAPHENE_NET_IPV6_HOST_PREFIX_LENGTH` | `48` | bits | IPv6 prefix counted as one host | reasoned |
| `GRAPHENE_NET_DEFAULT_MAX_CONNECTIONS_PER_HOST` | `2` | connections | default maximum_connections_per_host | unvalidated |
| `GRAPHENE_NET_DEFAULT_RESERVED_ADDRESS_FAMILY_PERCENT` | `25` | % of desired | default reserved_address_family_percent | unvalidated |
| `GRAPHENE_NET_MAXIMUM_OUTBOUND_CONNECTIONS_PER_GROUP` | `2` | connections | dialed connections per network group while other groups have candidates | reasoned |
| `GRAPHENE_NET_MAXIMUM_GROUP_SHARE_PERCENT` | `25` | % of maximum | accepted inbound connections one network group may hold for an inbound hello, more when too few groups exist | reasoned: 50 of the default 200 |
| `GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_RETRY_SEC` | `60` | s | wait before redialing a peer whose address pair is still in use after the short retries | reasoned: Linux TIME_WAIT |
| `GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRY_SEC` | `2` | s | wait before redialing a peer whose address pair was in use, for the first failures in a row | reasoned: our closing connection frees the pair within moments; loopback tcp_tw_reuse after 1 s |
| `GRAPHENE_NET_LOCAL_ENDPOINT_IN_USE_SHORT_RETRIES` | `3` | dials | failures in a row with the short wait before the long one applies | reasoned |
| `GRAPHENE_NET_SHARED_INBOUND_HOST_WARNING_INTERVAL_SEC` | `600` | s | log rate | n/a |
| `GRAPHENE_NET_SHARED_NODE_KEY_WARNING_INTERVAL_SEC` | `600` | s | log rate | n/a |
| `GRAPHENE_NET_HOST_LIMIT_RELAXED_LOG_INTERVAL_SEC` | `600` | s | log rate | n/a |
| `GRAPHENE_NET_DEFAULT_HOST_LIMIT_RELAX_DELAY_SEC` | `60` | s | default host_limit_relax_delay | unvalidated |
| `GRAPHENE_NET_MAX_RELAXED_CANDIDATES_PER_PASS` | `64` | candidates | bounds a relaxed connect pass | reasoned |
| `GRAPHENE_NET_MAX_HOST_LIMIT_REJECTIONS_COUNTED` | `2` | attempts | caps backoff for host-full rejections | reasoned |
| `GRAPHENE_NET_PRUNED_TAIL_GRACE_BLOCKS` | `20` | blocks | peer head lag behind our pruned tail | inherited/reasoned |

#### Send queue

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES` | `(1024 * 1024)` | bytes | send queue limit; past it the connection closes, besides one message at a time held outside it | reasoned: inherited from graphene |
| `GRAPHENE_NET_QUEUED_MESSAGE_OVERHEAD_BYTES` | `128` | bytes | what each queued message counts in the queue beside its body | measured: about 85 bytes a message, rounded up |
| `GRAPHENE_NET_TRANSACTION_BUDGET_BYTES` | `(MAXIMUM_QUEUED_MESSAGES_IN_BYTES / 2)` | bytes | the one transaction budget | derived: half of GRAPHENE_NET_MAXIMUM_QUEUED_MESSAGES_IN_BYTES |
| `GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_REPLY_BYTES` | `TRANSACTION_BUDGET_BYTES` | bytes | replies queued only below it, a larger one in the queue's one place outside its limit | derived: GRAPHENE_NET_TRANSACTION_BUDGET_BYTES |
| `GRAPHENE_NET_MAXIMUM_QUEUED_FAST_CONFIRM_INVENTORY_BYTES` | `(TRANSACTION_BUDGET_BYTES + 16 * 1024)` | bytes | fast-confirm inventory queued only below it, also while replies wait | reasoned |
| `GRAPHENE_NET_MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES` | `TRANSACTION_BUDGET_BYTES` | bytes | inventory queued only below it | derived: GRAPHENE_NET_TRANSACTION_BUDGET_BYTES |
| `GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_IDS_PER_MESSAGE` | `(MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES / 4 / 20)` | ids | ids per inventory we send | derived: 20 bytes an id |
| `GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_IDS_PER_PEER` | `(MAXIMUM_QUEUED_TRANSACTION_INVENTORY_BYTES / 20)` | ids | held-back inventory per peer | derived: 20 bytes an id |
| `GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_INVENTORY_AGE_MS` | `6000` | ms | held-back inventory age | reasoned: two 3 s block intervals |
| `GRAPHENE_NET_DROPPED_TRANSACTION_INVENTORY_REPORT_INTERVAL_SEC` | `10` | s | log rate | n/a |
| `GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLIES_PER_PEER` | `(2 * MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)` | transactions | held-back replies per peer | derived: 2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER |
| `GRAPHENE_NET_MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER` | `(8 * 1024 * 1024)` | bytes | held-back reply bytes per peer | reasoned |
| `GRAPHENE_NET_MAX_RELAYED_TRANSACTION_SIZE` | smaller of `MAX_MESSAGE_SIZE` and `MAX_DEFERRED_TRANSACTION_REPLY_BYTES_PER_PEER` | bytes | largest transaction cached for relay and advertised; a larger one could never be sent | derived |
| `GRAPHENE_NET_BLOCK_MESSAGES_PREPARED_AHEAD` | `4` | messages | blocks looked up ahead of sending | reasoned |
| `GRAPHENE_NET_MAXIMUM_BATCHED_SEND_BYTES` | `(64 * 1024)` | bytes | one socket write batch | reasoned: the size of one connection buffer |

#### Transaction fetching

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_MAX_TRANSACTIONS_PER_PEER_DURING_NORMAL_OPERATION` | `400` | transactions | one request | reasoned |
| `GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER` | `(2 * MAX_TRANSACTIONS_PER_PEER_DURING_NORMAL_OPERATION)` | transactions | per-peer item window | derived: two requests |
| `GRAPHENE_NET_MAX_UNJUDGED_TRANSACTIONS_PER_PEER` | `(2 * MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)` | transactions | per-peer share of the transactions in flight: submitted and not judged, plus requested and not received | derived: 2 * GRAPHENE_NET_MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER |
| `GRAPHENE_NET_MAX_TRANSACTION_BYTES_IN_FLIGHT_PER_PEER` | `TRANSACTION_BUDGET_BYTES` | bytes | per-peer byte window | derived: GRAPHENE_NET_TRANSACTION_BUDGET_BYTES |
| `GRAPHENE_NET_MAX_TRANSACTION_BYTES_PER_FETCH` | `TRANSACTION_BUDGET_BYTES` | bytes | one request | derived: GRAPHENE_NET_TRANSACTION_BUDGET_BYTES |
| `GRAPHENE_NET_INITIAL_TRANSACTION_SIZE_ESTIMATE` | `(64 * 1024)` | bytes | starting guess of a peer's mean transaction size, not a bound | unvalidated |
| `GRAPHENE_NET_TRANSACTION_FETCH_GATE_RECHECK_MS` | `100` | ms | gate re-check and minimum interval | unvalidated |
| `GRAPHENE_NET_MIN_TRANSACTIONS_PER_GATED_FETCH` | `20` | transactions | gated minimum per interval | unvalidated |
| `GRAPHENE_NET_GATED_FETCH_TRANSACTIONS_FOR_NEW_PEERS` | `5` | transactions | of the minimum per pass, what peers with no accepted delivery take while a peer with one has candidates | unvalidated: a quarter of the minimum |
| `GRAPHENE_NET_MAX_TRANSACTION_FETCH_HEADROOM_PERCENT_PER_PEER` | `25` | % of the gate threshold | expected bytes outstanding with one peer past which it gets no more of the headroom | unvalidated: about one byte window at the suggested threshold on 64 KiB blocks |
| `GRAPHENE_NET_GATED_FETCH_EXPIRY_WARNING_INTERVAL_SEC` | `30` | s | log rate | n/a |
| `GRAPHENE_NET_MAX_INVENTORY_SIZE_IN_MINUTES` | `1` | min | advertised-to-us inventory window | inherited/reasoned |
| `GRAPHENE_NET_MAX_TRX_PER_SECOND` | `1000` | tx/s | assumed network rate | reasoned: inherited from graphene |
| `GRAPHENE_NET_MAX_TRANSACTION_INVENTORY_PER_PEER` | `(MAX_INVENTORY_SIZE_IN_MINUTES * MAX_TRX_PER_SECOND * 60)` | ids | inventory a peer may advertise per window | derived: the window times GRAPHENE_NET_MAX_TRX_PER_SECOND |
| `GRAPHENE_NET_MAX_TRANSACTION_HOLD_SEC` | `600` | s | how long the inventory record of a held transaction outlives the inventory window at most | reasoned |
| `GRAPHENE_NET_MAX_ITEM_IDS_PER_INVENTORY_MESSAGE` | `MAX_TRANSACTION_INVENTORY_PER_PEER` | ids | largest inventory message accepted | derived: the window times GRAPHENE_NET_MAX_TRX_PER_SECOND |
| `GRAPHENE_NET_MAX_TRANSACTIONS_PER_FETCH_REQUEST` | `(2 * MAX_TRANSACTIONS_IN_FLIGHT_PER_PEER)` | transactions | largest request accepted | derived |
| `GRAPHENE_NET_INVENTORY_LIMIT_REPORT_INTERVAL_SEC` | `10` | s | log rate | n/a |

#### Block fetching

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_NORMAL_OPERATION` | `100` | blocks | blocks per peer per pass | inherited/reasoned |
| `GRAPHENE_NET_MAX_BLOCKS_PER_PEER_DURING_SYNCING` | `200` | blocks | default maximum_blocks_per_peer_during_syncing | inherited/reasoned |
| `GRAPHENE_NET_MAX_BLOCKS_PER_FETCH_REQUEST` | `MAX_BLOCKS_PER_PEER_DURING_SYNCING` | blocks | largest block request we send, whatever `maximum_blocks_per_peer_during_syncing` says | derived |
| `GRAPHENE_NET_MAX_BLOCKS_PER_SERVED_FETCH_REQUEST` | `(10 * MAX_BLOCKS_PER_PEER_DURING_SYNCING)` | blocks | largest block request accepted, served whole; a larger one ends the connection (see "Block requests a peer sends") | reasoned |
| `GRAPHENE_NET_MIN_BLOCK_IDS_TO_PREFETCH` | `20000` | ids | sync id prefetch | inherited/reasoned |
| `GRAPHENE_NET_MAX_BLOCKCHAIN_SYNOPSIS_IDS` | `1000` | ids | longest fetch_blockchain_item_ids synopsis accepted (honest: at most 34, 29 on mainnet) | reasoned |
| `GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_IDS` | `64` | ids | a longer synopsis is counted against its sender | derived: about twice the longest honest synopsis (34) |
| `GRAPHENE_NET_LONG_BLOCKCHAIN_SYNOPSIS_WINDOW_SEC` | `60` | s | how long a long synopsis is counted | reasoned |
| `GRAPHENE_NET_MAX_ANSWERED_LONG_BLOCKCHAIN_SYNOPSES` | `2` | synopses | long synopses per window answered; later ones unanswered, sender demoted as a block source | derived: honest nodes send none |
| `GRAPHENE_NET_MAX_LONG_BLOCKCHAIN_SYNOPSES` | `10` | synopses | long synopses per window before the connection ends | derived: honest nodes send none |
| `GRAPHENE_NET_MAX_BLOCK_IDS_PER_INVENTORY` | `10000` | ids | longest blockchain_item_ids_inventory accepted (the sender's page, `DEFAULT_MAX_BLOCK_IDS_TO_FETCH`) | derived |
| `GRAPHENE_NET_MAX_BLOCK_IDS_TO_GET_PER_PEER` | `(MIN_BLOCK_IDS_TO_PREFETCH + 4 * MAX_BLOCK_IDS_PER_INVENTORY)` | ids | sync block ids kept per peer | derived |
| `GRAPHENE_NET_MAX_NUMBER_OF_BLOCKS_TO_HANDLE_AT_ONE_TIME` | `200` | blocks | sync blocks in processing | inherited/reasoned |
| `GRAPHENE_NET_MAX_NUMBER_OF_BLOCKS_TO_PREFETCH` | `(100* MAX_NUMBER_OF_BLOCKS_TO_HANDLE_AT_ONE_TIME)` | blocks | sync blocks prefetched | inherited/reasoned |
| `GRAPHENE_NET_FUTURE_SYNC_BLOCKS_GRACE_PERIOD_SEC` | `(60 * 60)` | s | clock skew allowed in sync | inherited/reasoned |
| `GRAPHENE_NET_FUTURE_BLOCK_IDS_GRACE_BLOCKS` | `20` | blocks | advertised ids past our head | inherited/reasoned |
| `GRAPHENE_NET_REFUSED_BLOCKS_REMEMBERED` | `64` | blocks | refused blocks remembered (by id and legacy hash) so they are not fetched again | reasoned |
| `GRAPHENE_NET_BLOCK_REREQUEST_TIMEOUT_MS` | `1000` | ms | second block request deadline (doubles after); a stalled copy, or a request a peer doesn't read, is re-asked after this | reasoned |
| `GRAPHENE_NET_SECOND_BLOCK_SOURCE_DEADLINE_MS` | `400` | ms | first block request deadline: another advertiser is asked then | reasoned |
| `GRAPHENE_NET_BLOCK_DELIVERY_AVERAGE_WEIGHT` | `4` | parts | weight of the latest copy in a peer's running average delivery time (one part in this many), which ranks a block's sources | reasoned |
| `GRAPHENE_NET_SLOW_BLOCK_SOURCE_FACTOR` | `2` | times | a peer whose delivery average is more than this times the fastest connected proven peer's, plus the margin, is a slow source | reasoned |
| `GRAPHENE_NET_SLOW_BLOCK_SOURCE_MARGIN_MS` | `50` | ms | added to the slow-source bound so peers that differ by jitter are not slow next to each other | reasoned |
| `GRAPHENE_NET_FASTER_BLOCK_SOURCE_WAIT_MS` | `100` | ms | first request for a block advertised only by slow sources waits this long for a proven peer that is not slow | reasoned |
| `GRAPHENE_NET_FASTER_BLOCK_SOURCE_MISSES` | `3` | blocks | a peer that let the faster-source wait pass without advertising the block this many times in a row no longer sets the slow-source measure, until it advertises a block within the wait | reasoned |
| `GRAPHENE_NET_MAX_OUTSTANDING_REQUESTS_PER_BLOCK` | `3` | requests | concurrent requests for one block | reasoned |
| `GRAPHENE_NET_PROVEN_BLOCK_SOURCE_WAIT_MS` | `250` | ms | first request for a block advertised only by unproven or deprioritized peers waits this long for a proven advertiser; no wait while no proven peer that is not deprioritized is connected | reasoned |

#### Withholding

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_UNAVAILABLE_ITEM_DEMOTION_SEC` | `10` | s | demotion pair: transactions; strike spacing | reasoned |
| `GRAPHENE_NET_MAX_UNAVAILABLE_ITEM_STRIKES` | `3` | strikes | disconnect at this many | reasoned |
| `GRAPHENE_NET_UNAVAILABLE_ITEM_STRIKE_DECAY_SEC` | `600` | s | a strike is forgotten after it | reasoned |
| `GRAPHENE_NET_UNAVAILABLE_ANSWER_LIFETIME_SEC` | `(MAX_INVENTORY_SIZE_IN_MINUTES * 60)` | s | an item_not_available answer is a strike only if another peer delivers the item within it | derived |
| `GRAPHENE_NET_MAX_PENDING_UNAVAILABLE_ANSWERS` | `(64 * 1024)` | answers | answers waiting to be judged, node-wide; the oldest is forgotten past it | derived |
| `GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_COUNT` | `5` | disconnects | strike-disconnect breaker trips at this many; past it a peer is demoted, not disconnected | reasoned |
| `GRAPHENE_NET_WITHHOLDING_DISCONNECT_BREAKER_WINDOW_SEC` | `60` | s | its window | reasoned |
| `GRAPHENE_NET_BLOCK_FETCHING_DEMOTION_SEC` | `60` | s | demotion pair: blocks; also what a late block copy costs (no strike) | reasoned |
| `GRAPHENE_NET_TRANSACTION_BUSY_WINDOW_SEC` | `30` | s | a peer busy (item_busy) for more than half of it is demoted for transactions | reasoned |
| `GRAPHENE_NET_WITHHOLDING_WARNING_INTERVAL_SEC` | `60` | s | log rate | n/a |
| `GRAPHENE_NET_NOT_AVAILABLE_WARNING_INTERVAL_SEC` | `60` | s | log rate | n/a |

#### Liveness

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_ACTIVE_IGNORED_REQUEST_TIMEOUT_SECONDS` | `6` | s | documents the active_ignored_request_timeout default (6 s); not used in code | reasoned |
| `GRAPHENE_NET_MAX_TRANSACTION_REQUEST_TIMEOUTS_WHILE_DELIVERING` | `3` | timeouts | transaction request bound while delivering | reasoned |
| `GRAPHENE_NET_MAX_BLOCK_REQUEST_TIMEOUTS_WHILE_DOWNLOADING` | `2` | timeouts | block request bound while its bytes arrive; such a request leaves the per-block cap | reasoned |
| `GRAPHENE_NET_SEND_STALL_DISCONNECT_SEC` | `60` | s | the slow-reader rule | reasoned |
| `GRAPHENE_NET_PEER_DISCONNECT_TIMEOUT` | `20` | s | peer asked to close must close within it | inherited/reasoned |
| `GRAPHENE_NET_REFUSED_HELLO_CLOSE_SEC` | `2` | s | a connection whose hello we refused is closed by then, or once our messages are written | reasoned |
| `GRAPHENE_NET_FAILED_TERMINATE_TIMEOUT_SECONDS` | `120` | s | terminated connection deleted after it | inherited/reasoned |
| `GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_COUNT` | `5` | disconnects | invalid-block breaker trips at this many | reasoned |
| `GRAPHENE_NET_INVALID_BLOCK_DISCONNECT_BREAKER_WINDOW_SEC` | `60` | s | its window | reasoned |
| `GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_COUNT` | `5` | disconnects | body-mismatch breaker trips at this many | inherited/reasoned |
| `GRAPHENE_NET_BLOCK_BODY_MISMATCH_DISCONNECT_BREAKER_WINDOW_SEC` | `60` | s | its window | inherited/reasoned |
| `GRAPHENE_NET_REFUSED_PRODUCER_PEER_BAN_SEC` | `3600` | s | ban of a peer that delivered a sync block refused for its producer | reasoned |
| `GRAPHENE_NET_MAX_REFUSED_LIVE_BLOCKS_PER_PEER` | `20` | blocks | live blocks of a peer refused per window; past it, its blocks not on our head are ignored | reasoned |
| `GRAPHENE_NET_REFUSED_LIVE_BLOCKS_WINDOW_SEC` | `60` | s | its window | reasoned |
| `GRAPHENE_NET_MAX_UNCHECKED_BLOCKS_PER_PEER` | `40` | blocks | live and sync blocks of a peer kept unchecked per window; past it, its live and sync blocks not on our head are ignored | reasoned |
| `GRAPHENE_NET_BREAKER_STALL_OVERRIDE_SEC` | `60` | s | stall rule 1: breaker override | reasoned |
| `GRAPHENE_NET_STALLED_HEAD_RESYNC_SEC` | `60` | s | stall rule 2: sync restart | reasoned |
| `GRAPHENE_NET_DEFAULT_PEER_EXPANSION_TIMEOUT_SEC` | `90` | s | stall rule 3: default peer_expansion_timeout (0 = off) | measured: live check, no peer that delivered blocks closed |
| `GRAPHENE_NET_PEER_EXPANSION_EXTRA_CONNECTIONS` | `4` | connections | peer expansion dials at most this many past those held | reasoned |
| `GRAPHENE_NET_HEAD_BEHIND_SEC` | `60` | s | peer expansion starts only this far behind, silent-peer replacement only nearer | inherited/reasoned |
| `GRAPHENE_NET_SILENT_PEERS_KEPT_AT_LEAST` | `2` | connections | silent-peer replacement and expansion settle floor | inherited/reasoned |
| `GRAPHENE_NET_DEFAULT_SILENT_PEER_DISCONNECT_TIMEOUT_SEC` | `(30 * 60)` | s | stall rule 4: default silent_peer_disconnect_timeout | unvalidated |

#### Caches

| Name | Value | Unit | Purpose | Basis |
|---|---|---|---|---|
| `GRAPHENE_NET_MESSAGE_CACHE_DURATION_IN_BLOCKS` | `20` | blocks | block message cache lifetime, in applied blocks (a block only stored on a shorter fork doesn't count) | inherited/reasoned |
| `GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_DURATION_SEC` | `(MAX_INVENTORY_SIZE_IN_MINUTES * 60 + 30)` | s | transaction message cache lifetime, however many blocks pass | derived |
| `GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_MAX_BYTES` | `(128 * 1024 * 1024)` | bytes | transaction message cache bound; the oldest are dropped first past it, the unadvertised (held) ones before any advertised one | derived |
| `GRAPHENE_NET_TRANSACTION_MESSAGE_CACHE_EXPECTED_SIZE` | `(256 * 1024)` | transactions | cache index presize | derived |
| `GRAPHENE_NET_PRUNE_FAILED_IDS_MINUTES` | `15` | min | failed item ids kept | inherited/reasoned |
| `GRAPHENE_NET_BANDWIDTH_MONITOR_INTERVAL_SECONDS` | `1` | s | bandwidth sample interval | inherited/reasoned |
| `GRAPHENE_NET_DUMP_NODE_STATUS_INTERVAL_MINUTES` | `1` | min | status dump interval | inherited/reasoned |
| `GRAPHENE_NET_STATISTICS_REPORT_INTERVAL_SEC` | `30` | s | p2p_stats report interval | inherited/reasoned |
| `GRAPHENE_NET_STATISTICS_LOGGER` | `"p2p_stats"` | logger | p2p_stats logger name | n/a |
| `GRAPHENE_NET_RELAY_SAMPLE_ONE_IN` | `64` | transactions | relay sample rate | inherited/reasoned |
| `GRAPHENE_NET_RELAY_SAMPLE_LOGGER` | `"p2p_relay_sample"` | logger | relay sample logger name | n/a |
