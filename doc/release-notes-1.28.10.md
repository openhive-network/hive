# Hive 1.28.10 release notes: what operators should know

This release changes the peer-to-peer layer of `hived`. It needs no hardfork, but the state must be rebuilt once: a
1.28.10 node refuses the `shared_memory.bin` of 1.28.8 or 1.28.9-rc2 (see "Upgrading: the state must be rebuilt"
below). Nodes of 1.28.8 and 1.28.9-rc2 stay peers of 1.28.10 nodes. The points below are what an operator may
notice, or may have to change in their configuration. `libraries/net/README.md` describes the p2p layer in full.

## Upgrading: the state must be rebuilt

1.28.10 records the layout of every container in `shared_memory.bin` and checks it at each start. 1.28.8 and
1.28.9-rc2 do not record it, so 1.28.10 refuses their state. It logs `The layout of <container> is not recorded in
shared_memory_file: it was created by a build that does not record container layouts. A replay (or a snapshot load)
is needed.` and exits with code 78. The block log is not affected. `doc/state-container-layouts.md` describes the
check.

How to rebuild it depends on the build you come from: 1.28.10 loads a snapshot written by 1.28.9-rc2, but not one
written by 1.28.8, whose state is defined differently. A snapshot needs free disk space of about 60 % of the state
(`shared_memory.bin` in use plus the comment archive directory).

The `state_snapshot` plugin must be enabled (`plugin = state_snapshot` in `config.ini`) to dump or load a snapshot. A
snapshot is written to and read from `<snapshot-root-dir>/<name>`; `snapshot-root-dir` defaults to `snapshot` under
the data directory. Keep the rest of the configuration, the plugins included, the same before and after the upgrade.
With the docker image, pass the options as arguments to the container; the data directory inside it is
`/home/hived/datadir`.

### From 1.28.9-rc2: through a snapshot (recommended)

1. Stop the running 1.28.9-rc2 node.
2. Start it once more, so that it writes a snapshot of its state and exits before it syncs:

   ```
   hived -d <data-dir> --dump-snapshot=pre-1.28.10 --exit-before-sync
   ```

3. Start 1.28.10 on the same data directory, loading that snapshot:

   ```
   hived -d <data-dir> --load-snapshot=pre-1.28.10
   ```

   The load replaces the old state. The node then syncs the blocks it missed while it was down and follows the
   network.

4. Restart it later without `--load-snapshot`: later starts need no option. Starting again with the option would
   load the old snapshot once more.

5. Keep the `pre-1.28.10` snapshot until you are sure you will not go back (see "Going back to 1.28.8 or
   1.28.9-rc2").

The node is down from step 1 until it has caught up after step 3: for the dump, the load and the sync of the blocks
produced meanwhile.

### From 1.28.8

1.28.10 cannot load a snapshot written by 1.28.8. Before anything else, keep a copy of the 1.28.8 state files
(`shared_memory.bin` and the comment archive directory, `comments-rocksdb-storage`) if you may want to go back to
1.28.8 without a replay (see "Going back to 1.28.8 or 1.28.9-rc2"). Then do one of the following:

- **Replay** (fully self-verified): stop the 1.28.8 node and start 1.28.10 with `--force-replay`. It rebuilds the
  state from your block log and then syncs. The node is down for the whole replay, which takes much longer than a
  snapshot load.
- **Load a published 1.28.10 snapshot**: download
  `https://gtg.openhive.network/get/snapshot/exchange/hive-1.28.10-<YYYYMMDD>-exchange.tgz`. In the same directory,
  `latest-1.28.10.tgz` is the newest snapshot of 1.28.10, `SHA256SUMS` covers every file (check the download with
  `sha256sum -c --ignore-missing SHA256SUMS`) and `example-exchange-config.ini` is the configuration the snapshot was
  made with. The archive unpacks into a directory of the same name: unpack it into `<snapshot-root-dir>`, stop the
  1.28.8 node and start 1.28.10 with `--load-snapshot=hive-1.28.10-<YYYYMMDD>-exchange`. The snapshot is made by the
  release binary in that exchange configuration: an exchange whose tracked accounts are in it uses it as is; seed,
  witness and broadcaster nodes remove the plugins they do not need. Your existing block log must reach at least the
  snapshot's block. The node then syncs the rest. A downloaded snapshot is
  state you did not compute yourself: 1.28.10 checks its invariants when it loads it, but an operator who wants a
  fully self-verified node should replay instead. Restart later without `--load-snapshot`.

### Through a replay, from either build

Stop the old node and start 1.28.10 with `--force-replay`. It rebuilds the state from the block log and then syncs.
A replay of mainnet takes much longer than a snapshot load, and the node is down for all of it.

## Block requests

A 1.28.10 node asks its peers for at most 200 blocks in one request, whatever `maximum_blocks_per_peer_during_syncing`
says. It serves a peer's request for up to 2,000 blocks in full and disconnects a peer that asks for more in one
request.

1.28.8 and 1.28.9-rc2 nodes ask for as many blocks as their `maximum_blocks_per_peer_during_syncing` says (200 by
default) and serve requests of any size. 1.28.10 nodes serve such a node set up to 2,000 in full, so it syncs from
them; one set higher loses its connections to 1.28.10 nodes whenever it syncs. Set it to 2,000 or less, or upgrade it.

## Refused dialers wait before they redial

A 1.28.10 node that refuses a connection (because it is full, the peer's host is at the per-host limit, or the peer is
incompatible) tells the dialer why. A 1.28.10 dialer counts the refusal as a failed attempt and waits longer before
each new attempt. For a per-host refusal the wait stops growing at three times `peer_connection_retry_timeout`. Nodes
of 1.28.8 and 1.28.9-rc2 also count a refusal as a failed attempt and wait (failures + 1) times
`peer_connection_retry_timeout` (30 s by default) before the next one; only 1.28.9-rc2's "already connected" refusal
is not counted. Expect such attempts in the logs until those nodes upgrade.

## The per-host limit behind a proxy

A 1.28.10 node holds at most 2 connections to one host (an IPv4 address or an IPv6 /48) by default
(`p2p-max-connections-per-host`). Some proxies rewrite the source address of every inbound connection, for example
docker-proxy, or rootless Docker with its default port forwarding. Behind such a proxy every inbound peer seems to
come from the proxy's address. The node then refuses inbound peers past the limit. It also closes inbound connections
past the limit to make room for peers it dials on other hosts. The node logs a warning when most of its inbound peers
come from one host. The warning names that host, `p2p-host-limit-exempt` and `host_limit_exempt_subnets`. To fix
this, do one of the following (the first two are recommended):

- publish the p2p port without the proxy, for example with host networking;
- turn the limit off with `p2p-max-connections-per-host = 0`;
- exempt the proxy's address: `p2p-host-limit-exempt = 172.17.0.1`, or `host_limit_exempt_subnets` in
  `p2p-parameters`, which replaces the default list, so list loopback there again. An exempt address is exempt from
  the per-host limit only: its connections still count toward the node's limit on inbound connections that are
  still handshaking, so behind a proxy that limit applies to all inbound peers together.

Seed nodes and `add_node` targets are dialed past the limit. Their connections still count toward their host's limit.

## Approvals are no longer passed on when they change nothing

A fast-confirm (a transaction holding one `witness_block_approve_operation`) is no longer relayed when the node
ignored it. The node ignores it when its witness is not on the schedule, when its block is already irreversible, or
when an approval at least as new from that witness is already recorded. The node decides this before checking the
signature. Approvals that can still help their block are relayed as before.

An approval sent through the API (`network_broadcast_api`, `condenser_api` and the other broadcast calls) that the
node does not record for one of these reasons is now refused with an error and not relayed. 1.28.9-rc2 accepted some
of them, for example one that is not newer than the approval already recorded, without an error. A witness's own
approvals are not affected.

## The transaction fetch gate is off by default

While its pending transactions are larger than a threshold, the fetch gate lets the node request only a small, fixed
number of transactions at a time from all its peers together. Blocks are fetched as always. In 1.28.10 the gate is
off by default. To turn it on, set `p2p-transaction-fetch-gate-threshold` to a size (for example `300M`). The value it is best set to, and how it interacts with
`max-mempool-size`, `rc-flood-level` and `rc-flood-relay-percent`, are given in `hived --help` and under "Relaying and
the fetch gate" in `libraries/net/README.md`.

With the gate off, a flood of transactions costs a node more CPU and memory than with the gate on; normal traffic is
not affected. The cost is highest on a relay with large blocks, which can need several times the CPU and about twice
the memory, and drops many transactions from its pool. With small blocks the difference is small. A producer that is
flooded directly delivers nearly all its fast confirms either way, and slightly more with the gate off.

A node that may be flooded and is short of CPU or memory, such as a relay with large blocks, can turn the gate on. A
producer that is flooded directly delivers its fast confirms best with the gate off.

In the first blocks of a flood, a flooded producer's fast confirms can reach its peers late, then on time again. Builds before this release show the same delay.

A node that relays transactions it held back during a flood releases them as fast as blocks include what it relayed.
Pacing that release more slowly was deferred to after 1.28.10.

## Account history and HAF data: delegate_rc is reported as its own operation

A `delegate_rc_operation` sent inside a `custom_json_operation` (the only way before HF29) is now reported as an
operation of its own, right after the `custom_json_operation` that carries it, with the carrier's `op_in_trx`. This
holds for every block since HF26. Operation 37 is named `delegate_rc_operation`. Account history and HAF data built by
1.28.10 therefore differ from those built by 1.28.9-rc2 or earlier for every block since HF26 that holds such a
`custom_json`:

- An API node whose account history was built by an older build serves the old form for past blocks and the new
  form for new ones until it rebuilds its account history (replay, or a snapshot made by 1.28.10).
- A HAF database built by an older build holds the old form. Rebuild it from 1.28.10, or make the applications that
  read it handle both forms (an operation 37 row after the carrying `custom_json` row, with the same `op_in_trx`).

## Not in this release

Two known limits of syncing are not addressed in 1.28.10 and are planned for a later release:

- While a node syncs, a peer that is slow to deliver the blocks it was asked for can delay the node's progress
  through that batch for some time, because a requested block is asked of a second peer only after the first one
  delivers nothing for several seconds. After the upgrade, start block producers with peers you know until they are
  in sync.
- The number of blocks a syncing node lists as still to fetch is bounded by the id lists it receives, not by a
  separate limit.

### Long network splits

A 1.28.10 node checks a block of another branch against the state at the point where the branches split: the
schedule, the signing keys set on that branch, and the share of blocks by top-voted witnesses. A block that passes is
kept and relayed like any other; one that does not is kept aside, a limited number at a time. After a long split, a
node on the shorter side therefore switches to the longer branch, as earlier releases do, including when witnesses
changed their signing keys or the schedule changed during the split.

Peers that send a node many blocks crafted to fill the room for blocks kept aside can still keep that node on the
shorter side of a long split. Such blocks are not relayed, so only the node they are sent to is affected, and the
attacker must also bring that node the honest blocks of the longer branch itself. A plain restart heals the node: it
goes back to its last irreversible block and syncs the longer branch, as long as it reaches at least one peer on
that branch. Watch for a node whose last irreversible block stops moving while the network's moves on.

Also without such blocks, a block producer on the shorter side can stay on its own branch after a split heals, as in
earlier releases. After a split, a producer whose last irreversible block stops moving while the network's moves on
should restart its node; it then syncs the longer branch.

## node_config.json keeps only what the operator set

`node_config.json` in the p2p data directory used to hold the whole p2p configuration of the build that first wrote
it. That froze the build's defaults: a default changed in a later release did not reach the node. Now the file keeps
the node's key, the listening settings, and any field the operator wrote into it. Every other field takes the default
of the build that runs. Values given in `p2p-parameters` apply to the run they are given for and are not saved.

A file written by 1.28.8 or 1.28.9-rc2 still loads. Its values equal to those releases' defaults are taken as
defaults. The other values are kept as the operator's. At start the node rewrites the file in the new form.

`hived` now logs a warning for each key of `p2p-parameters` it does not know, such as the removed
`idle_peer_disconnect_timeout`, and goes on without it.

## Each node needs a key of its own

A node is told apart from others by the key its hello proves (the key in `node_config.json`, or `private_key` in
`p2p-parameters`), no longer by the node id the hello carries, which is not signed. A connection that claims another
node's node id with a key of its own no longer keeps that node out of a 1.28.10 node. Released 1.28.8 and 1.28.9-rc2
peers still judge connections by node id.

Two nodes that share a key, for example because one data directory was copied from the other, now refuse each other
as a duplicate key, and the node logs a warning that names the setting to change. Give one of them another key:
remove `node_config.json` from its p2p data directory (the node then makes a new key) or set `private_key`.

When a backup node is made by copying the primary's data directory, delete `node_config.json` from the copy's p2p
data directory before starting it. The file holds the node key and exists once the primary has been restarted at
least once; a copy that keeps it shares the primary's key and node id.

## Peer database

The peer database (`peers.json` in the p2p data directory) holds at most 1,000 records. Addresses learned from one
address group (an IPv4 /24 or an IPv6 /48), and from one larger network (an IPv4 /16 or an IPv6 /32), are each held to a
share of it. Addresses of seed nodes and `add_node` targets are always kept. A file written by 1.28.8 or 1.28.9-rc2
loads, and the file 1.28.10 writes loads in those releases.

Behind a proxy that rewrites the source address of every inbound connection (docker-proxy, or rootless Docker with its
default port forwarding), all addresses learned from inbound peers count as learned from the proxy's address, so they
share one group's share. Exempting the proxy from the per-host limit does not lift that. Publishing the p2p port
without the proxy, for example with host networking, does.

## Long sync synopses are limited

A peer that sends many long sync synopses in a short time (more than 64 block ids each, which honest nodes, released
ones included, never send) is first answered no more and demoted as a block source, then disconnected.

## Block producers

Upgrade the backup signing node first, while the primary keeps producing:

1. Upgrade the backup node as above and wait until it is synced and follows the head. On 1.28.8, do it by replay or
   from the published snapshot well before you plan to switch the key.
2. Switch the witness's signing key to the backup node (`witness_set_properties` or `update_witness`) and check that
   it produces its blocks.
3. Upgrade the primary node the same way, wait until it follows the head, and switch the signing key back.

A node is down from the moment it is stopped until it has rebuilt its state and caught up with the network. Never let
two nodes sign with the same key at once.

Move every producing node off 1.28.8, backups and timeshare producers included. While 17 or more producers run
1.28.9-rc2 or later, a transaction that 1.28.8 accepts but later builds refuse makes the block of the next 1.28.8
producer that includes it refused by the network, which costs that producer its slot. The 1.28.8 nodes rejoin within
seconds; 1.28.9-rc2 behaves the same.

## Going back to 1.28.8 or 1.28.9-rc2

Do not start 1.28.8 or 1.28.9-rc2 on state that 1.28.10 created: it cannot use it. 1.28.9-rc2 refuses it and exits
with code 78; 1.28.8 stops at an assertion and exits with code 255. Neither changes the state or the block log, so
1.28.10 opens them normally afterwards. To go back, give the old build state of its own:

- to 1.28.9-rc2: load the snapshot kept from before the upgrade (`hived -d <data-dir> --load-snapshot=pre-1.28.10`),
  or a snapshot written by 1.28.10;
- to 1.28.8: restore the copy of `shared_memory.bin` and the comment archive directory kept from before the upgrade,
  or replay with 1.28.8. 1.28.8 cannot load a snapshot written by 1.28.10 or 1.28.9-rc2.

Then the old build syncs the blocks since; with the pre-upgrade snapshot or state copy it replays every block
produced since the upgrade from the block log first. Keep the pre-upgrade copy or snapshot until you are sure.

A `node_config.json` rewritten by 1.28.10 may also hold no `listen_endpoint`. A released node that reads such a
file listens on port 0, so peers cannot dial it. Before starting a released build on the same data directory, remove
`node_config.json` (the node then makes a new key) or set `p2p-endpoint`.
