from __future__ import annotations

import contextlib
import itertools
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

import pytest

import test_tools as tt
from python.functional.p2p_load import __main__ as cli
from python.functional.p2p_load import (
    harness,
    hived_options,
    node_logs,
    p2p_loggers,
    p2p_parameters,
    procfs,
    remote,
    replay_template,
    report,
    topology,
)
from python.functional.p2p_load.analysis import STABLE_IDLE_BLOCKS, Run
from python.functional.p2p_load.harness import TEMPLATE_ROOT
from python.functional.p2p_load.host_lock import CONTAINER_PREFIX, HarnessBusyError, HostLock
from python.functional.p2p_load.spec import RunSpec

# `hived --help` as boost prints it: the default JSON is wrapped, without spaces, over indented lines
_HELP_WITH_DELAYS = """  --p2p-parameters arg
          P2P network parameters. (Default: {"listen_endpoint":"0.0.0.0:0","accept_incoming_connections":true,"wait_if_
          endpoint_is_busy":true,"peer_inactivity_timeout":5,"transaction_flush_delay_microseconds":1000,"fetch_items_m
          inimum_interval_microseconds":5000,"maximum_transactions_in_flight":10000} )
  --pacemaker-source arg
"""
_HELP_WITHOUT_DELAYS = """  --p2p-parameters arg
          P2P network parameters. (Default: {"listen_endpoint":"0.0.0.0:0","accept_incoming_connections":true,"wait_if_
          endpoint_is_busy":true,"peer_inactivity_timeout":5} )
"""

_HELP_WITH_IDLE_PEER_SENTENCE = """  --p2p-parameters arg
          P2P network parameters. idle_peer_disconnect_timeout is the seconds
          an active peer may deliver no block while this node is behind and
          another peer delivers blocks, before it is replaced and kept out for
          as long; 0 disables replacing idle peers, the default (180 enables
          it). (Default: {"listen_endpoint":"0.0.0.0:0","accept_incoming_connec
          tions":true,"wait_if_endpoint_is_busy":true,"peer_inactivity_timeout"
          :5} )
  --pacemaker-source arg
"""

_HELP_WITH_PEER_EXPANSION_STEPS = """  --p2p-parameters arg
          P2P network parameters. peer_expansion_timeout, N seconds, adds
          peers when none delivers blocks: 1. It starts when this node's head
          is more than 60 s old and no peer has delivered a block for N s. 2.
          It keeps every current peer and dials up to 4 extra peers, preferring
          new hosts; they get N s to deliver a block. 3. If a new peer
          delivers, it is kept and old peers that delivered nothing are closed
          down to the desired connection count; if none delivers, the extra
          peers are closed and the originals kept. 4. The next trial starts no
          sooner than N s after the previous one ended. 0 disables it.
          (Default: {"listen_endpoint":"0.0.0.0:0","accept_incoming_connection
          s":true,"wait_if_endpoint_is_busy":true,"peer_inactivity_timeout":5,"
          peer_expansion_timeout":90} )
  --pacemaker-source arg
"""


def test_only_given_parameters_known_to_the_binary_are_applied() -> None:
    new_build = p2p_parameters.defaults_from_help(_HELP_WITH_DELAYS)
    old_build = p2p_parameters.defaults_from_help(_HELP_WITHOUT_DELAYS)
    assert new_build["fetch_items_minimum_interval_microseconds"] == 5000
    given = {"transaction_flush_delay_microseconds": 0}

    on_new = p2p_parameters.select(given, new_build)
    on_old = p2p_parameters.select(given, old_build)
    unset = p2p_parameters.select({}, new_build)

    assert on_new.applied == {"transaction_flush_delay_microseconds": 0}
    assert on_new.unsupported == []
    assert on_old.applied == {}
    assert on_old.unsupported == ["transaction_flush_delay_microseconds"]
    assert unset.applied == {}


def test_the_default_is_read_whatever_sentences_precede_it() -> None:
    before_idle_peer_sentence = p2p_parameters.defaults_from_help(_HELP_WITHOUT_DELAYS)
    with_idle_peer_sentence = p2p_parameters.defaults_from_help(_HELP_WITH_IDLE_PEER_SENTENCE)

    with_peer_expansion_steps = p2p_parameters.defaults_from_help(_HELP_WITH_PEER_EXPANSION_STEPS)

    assert with_idle_peer_sentence == before_idle_peer_sentence
    assert with_peer_expansion_steps == {**before_idle_peer_sentence, "peer_expansion_timeout": 90}
    assert with_idle_peer_sentence == {
        "listen_endpoint": "0.0.0.0:0",
        "accept_incoming_connections": True,
        "wait_if_endpoint_is_busy": True,
        "peer_inactivity_timeout": 5,
    }


def test_help_without_p2p_parameters_is_refused() -> None:
    with pytest.raises(p2p_parameters.P2pParametersError):
        p2p_parameters.defaults_from_help("  --p2p-endpoint arg\n")


def test_config_check_tells_set_unset_and_wrong_parameters_apart(tmp_path: Path) -> None:
    config = tmp_path / "config.ini"
    config.write_text('p2p-endpoint = 127.0.0.1:2001\np2p-parameters = {"transaction_flush_delay_microseconds": 0}\n')
    p2p_parameters.verify_config(config, {"transaction_flush_delay_microseconds": 0})
    with pytest.raises(p2p_parameters.P2pParametersError):
        p2p_parameters.verify_config(config, {})

    config.write_text("p2p-endpoint = 127.0.0.1:2001\n")
    p2p_parameters.verify_config(config, {})
    with pytest.raises(p2p_parameters.P2pParametersError):
        p2p_parameters.verify_config(config, {"transaction_flush_delay_microseconds": 0})


@pytest.mark.testnet
def test_node_config_carries_exactly_the_applied_parameters() -> None:
    defaults = p2p_parameters.binary_defaults(tt.paths_to_executables.get_path_of("hived"))
    assert "transaction_flush_delay_microseconds" in defaults
    given = {"transaction_flush_delay_microseconds": 0, "no_such_p2p_parameter": 1}
    selection = p2p_parameters.select(given, defaults)
    assert selection.unsupported == ["no_such_p2p_parameter"]

    configured, default = tt.InitNode(), tt.InitNode()
    configured.config.p2p_parameters = json.dumps(selection.applied)
    for node in (configured, default):
        node.run()

    p2p_parameters.verify_config(configured.config_file_path, {"transaction_flush_delay_microseconds": 0})
    p2p_parameters.verify_config(default.config_file_path, {})


def test_a_second_run_on_the_host_is_refused(tmp_path: Path) -> None:
    lock_path = tmp_path / "lock"
    with HostLock(lock_path, list_containers=list), pytest.raises(HarnessBusyError, match="holds"):
        HostLock(lock_path, list_containers=list).__enter__()
    with HostLock(lock_path, list_containers=list):  # released when the first run ended
        pass


@pytest.mark.parametrize("container", ["p2p-load-other-run", "w877-old", "w877x-1075-ch-i-a", "w877z-z77-smoke"])
def test_a_running_harness_container_refuses_the_run(tmp_path: Path, container: str) -> None:
    with pytest.raises(HarnessBusyError, match=container):
        HostLock(tmp_path / "lock", list_containers=lambda: ["unrelated", container]).__enter__()
    with HostLock(tmp_path / "lock", list_containers=lambda: ["unrelated"]):  # the refused attempt left no lock
        pass


_ENDPOINTS = {"witness": "10.0.0.1:2001", "colony0": "10.0.0.2:2002"}


@pytest.mark.parametrize(
    ("changes", "error"),
    [
        ({"topology": "ring"}, "topology"),
        ({"topology": "diamond", "relays": 1}, "at least two relays"),
        ({"topology": "star", "relays": 1}, "relays"),
        ({"colony_mixes": {"0": "huge"}}, "mix must be"),
        ({"colony_mixes": {"1": "large"}}, "colony index"),
        ({"colony_late_blocks": {"0": 5}}, "late colony"),
        ({"node_hived": {"relay3": "/bin/true"}}, "roles"),
        ({"colony_ports": {"1": 4000}}, "colony index"),
        ({"remote_host": "steem-2"}, "remote roles"),
        ({"remote_roles": ["colony0"]}, "remote host"),
        ({"remote_host": "steem-2", "remote_roles": ["colony7"], "endpoints": _ENDPOINTS}, "colony7"),
        ({"remote_host": "steem-2", "remote_roles": ["witness"], "endpoints": _ENDPOINTS}, "witness runs on the local"),
        ({"remote_host": "steem-2", "remote_roles": ["colony0"], "endpoints": {}}, "no p2p endpoint"),
        (
            {"remote_host": "steem-2", "remote_roles": ["colony0"], "endpoints": _ENDPOINTS, "netem_ms": 50},
            "netem",
        ),
        (
            {
                "remote_host": "steem-2",
                "remote_roles": ["observer"],
                "endpoints": _ENDPOINTS,
                "late_observer_blocks": 2,
            },
            "late observer",
        ),
        ({"hived_options": [["relay1", "max-mempool-size", "1G"]]}, "neither a role of this run"),
        ({"hived_options": [["relays", "max-mempool-size", "1G"]]}, "this run has none"),
        ({"hived_options": [["all", "Max_Mempool", "1G"]]}, "not an option name"),
        ({"hived_options": [["all", "p2p-parameters", "{}"]]}, "use --p2p-parameter"),
        ({"hived_options": [["all", "max-mempool-size", "1G\nplugin = debug_node"]]}, "one non-empty line"),
        ({"hived_options": [["all", "log-logger", "debug"]]}, "not JSON"),
        ({"hived_options": [["all", "log-logger", '{"level": "debug"}']]}, "logger object with a name"),
        ({"hived_options": [["colonies", "max-mempool-size", "1G"], ["colonies", "max-mempool-size", "2G"]]}, "both"),
        ({"oversized_txs": -1}, "must not be negative"),
        ({"oversized_txs": 1, "blocks": 30, "oversized_tx_bytes": 1024 * 1024}, "more than 1048576 and at most"),
        ({"oversized_txs": 1, "blocks": 30, "oversized_tx_bytes": 2 * 1024 * 1024}, "at most 2096896 bytes"),
        ({"oversized_txs": 3, "blocks": 20}, "3 oversized transactions need 21 loaded blocks"),
        (
            {
                "oversized_txs": 1,
                "blocks": 30,
                "remote_host": "steem-2",
                "remote_roles": ["colony0"],
                "endpoints": _ENDPOINTS,
            },
            "colony on the local host",
        ),
    ],
)
def test_spec_validation(changes: dict[str, Any], error: str) -> None:
    spec = _spec(**changes)
    with pytest.raises(ValueError, match=error):
        spec.validate()


def test_the_most_specific_hived_option_wins_on_each_node() -> None:
    p2p_debug, p2p_all = '{"name":"p2p","level":"debug"}', '{"name":"p2p","level":"all"}'
    spec = _spec(
        topology="chain",
        colonies=2,
        relays=1,
        hived_options=[
            ["colony1", "max-mempool-size", "2G"],
            ["all", "max-mempool-size", "1G"],
            ["colonies", "max-mempool-size", "0"],
            ["all", "log-logger", p2p_debug],
            ["relay1", "log-logger", p2p_all],
            ["all", "log-logger", '{"name":"sync","level":"debug"}'],
        ],
    )
    spec.validate()

    assert spec.hived_options_of("witness") == [
        ("max-mempool-size", "1G"),
        ("log-logger", p2p_debug),
        ("log-logger", '{"name":"sync","level":"debug"}'),
    ]
    assert spec.hived_options_of("colony0")[0] == ("max-mempool-size", "0")
    assert spec.hived_options_of("colony1")[0] == ("max-mempool-size", "2G")
    assert ("log-logger", p2p_all) in spec.hived_options_of("relay1")
    assert ("log-logger", p2p_debug) not in spec.hived_options_of("relay1")


# what hived writes as its default config.ini: commented options, some with defaults, and their descriptions
_DEFAULT_CONFIG = f"""# Appender definition JSON. Obeys the format {{"appender", "stream", "file"}} ...
# log-appender = {{"appender":"stderr","stream":"std_error"}} {{"appender":"p2p","file":"logs/p2p/p2p.log"}}

# log-console-appender = {" "}
# Postponed transactions that exceed limit are dropped from pending. Setting 0 means only pending transactions ...
# max-mempool-size = 100M

# Pending transactions size (e.g. 300M) above which the node requests only 20 transactions per 100 ms ...
# p2p-transaction-fetch-gate-threshold = {" "}
"""


def test_hived_options_are_known_from_the_default_config_hived_writes(tmp_path: Path) -> None:
    known = hived_options.options_from_default_config(_DEFAULT_CONFIG)

    assert known == {"log-appender", "log-console-appender", "max-mempool-size", "p2p-transaction-fetch-gate-threshold"}
    hived = tmp_path / "hived"
    hived_options.check_known(hived, [("max-mempool-size", "1G")], known)
    with pytest.raises(hived_options.HivedOptionsError, match="has no config option max-mempol-size"):
        hived_options.check_known(hived, [("max-mempol-size", "1G")], known)


@dataclass(slots=True)  # as test-tools' config: no attribute but its fields
class _NodeConfig:
    log_logger: str | None = None
    shared_file_size: str | None = None
    plugin: list[str] = field(default_factory=list)


def test_hived_options_go_into_the_config_and_a_logger_level_replaces_the_harness_one(tmp_path: Path) -> None:
    config = _NodeConfig(
        log_logger=p2p_loggers.with_loggers(p2p_loggers.with_debug_default(None), ["p2p_stats"]),
        plugin=["witness"],
    )
    options = [
        ("log-logger", '{"name":"p2p_stats","level":"debug","appender":"p2p"}'),
        ("log-logger", '{"name":"p2p","level":"debug","appender":"p2p"}'),
        ("max-mempool-size", "1G"),
        ("shared-file-size", "8G"),
        ("plugin", "account_by_key"),
        ("p2p-transaction-fetch-gate-threshold", "0"),
    ]

    hived_options.apply(config, options)

    assert config.shared_file_size == "8G"
    assert config.plugin == ["witness", "account_by_key"]
    logger_line, *extra = (config.log_logger or "").split("\n")
    assert p2p_loggers.logger_entries(logger_line) == [
        {"name": "default", "appender": "stderr", "level": "debug"},
        {"name": "p2p_stats", "level": "debug", "appender": "p2p"},
        {"name": "p2p", "level": "debug", "appender": "p2p"},
    ]
    assert extra == ["max-mempool-size = 1G", "p2p-transaction-fetch-gate-threshold = 0"]
    config_ini = tmp_path / "config.ini"
    config_ini.write_text(f"log-logger = {config.log_logger}\nplugin = witness\nplugin = account_by_key\n")
    with pytest.raises(hived_options.HivedOptionsError, match="no shared-file-size = 8G"):
        hived_options.verify_config(config_ini, options)
    config_ini.write_text(f"{config_ini.read_text()}shared-file-size = 8G\n")
    hived_options.verify_config(config_ini, options)
    p2p_loggers.verify_config(config_ini, ["p2p_stats"])


@pytest.mark.testnet
def test_a_node_runs_with_its_hived_options_in_its_config() -> None:
    hived = tt.paths_to_executables.get_path_of("hived")
    known = hived_options.config_options(hived)
    options = [
        ("max-mempool-size", "1G"),
        ("p2p-transaction-fetch-gate-threshold", "0"),
        ("log-logger", '{"name":"p2p","level":"debug","appender":"p2p"}'),
    ]
    hived_options.check_known(hived, options, known)
    with pytest.raises(hived_options.HivedOptionsError):
        hived_options.check_known(hived, [("replay-blockchain", "1")], known)  # a command line option only
    node = tt.InitNode()
    node.config.log_logger = p2p_loggers.with_debug_default(node.config.log_logger)

    hived_options.apply(node.config, options)
    node.run()

    hived_options.verify_config(node.config_file_path, options)
    node.wait_number_of_blocks(1)
    p2p_log = "".join(path.read_text() for path in (node.directory / "logs" / "p2p").glob("p2p*.log*"))
    assert "p2p_network_connect_loop" in p2p_log  # a p2p debug line


_T0 = 1_763_445_600  # 2025-11-18T06:00:00 UTC: when block 100 is logged; every block 3 s later


def _log_time(seconds: float, digits: int) -> str:
    stamp = datetime.fromtimestamp(_T0 + seconds, UTC)
    return stamp.strftime("%Y-%m-%dT%H:%M:%S.%f")[: 20 + digits]


def _block_stats(num: int, txs: int, offset_us: int, arrival_us: int, inc: int, kind: str) -> str:
    stats = {
        "num": num,
        "type": kind,
        "txs": txs,
        "offset": offset_us,
        "before": {"inc": inc},
        "exec": {"offset": arrival_us},
    }
    prefix = f"{_log_time(3 * (num - 100), 6)} block_flow_control.cpp:127 on_end_of_apply_block ] "
    return f"{prefix}Block stats:{json.dumps(stats)}\n"


def _p2p_statistics(logged_at: int, requested: int, examined: int, completions: int) -> str:
    """A report as fc writes it: large integers and every double as strings."""
    report = {
        "seconds": 30,
        "fetch": {
            "wakes": 300,
            "candidates_examined": examined,
            "items_requested": requested,
            "items_expired": 0,
            "items_queued": 5,
            "scheduling_us": 300_000,
        },
        "handoff": {
            "submissions": completions,
            "completions": completions,
            "in_flight": 3,
            "max_in_flight": 700 if examined == requested else 9000,
            "mean_in_flight": "120.00000000000000000",
            "completion_latency": {
                "lt100us": 0,
                "lt250us": completions // 4,
                "lt500us": completions // 2,
                "lt1000us": completions // 4,
                "lt2000us": 0,
                "lt5000us": 0,
                "ge5000us": 0,
            },
            "limit_waits": 0,
            "limit_wait_us": 0,
        },
        "send": {
            "writes": 600,
            "messages_per_write": "2.50000000000000000",
            "bytes_per_write": "1000.00000000000000000",
        },
        "transaction_requests": {
            "requests": 200,
            "transactions_per_request": "60.00000000000000000",
            "byte_cap_bound": 10,
        },
        "withholding": {
            "not_available_answers": 4,
            "busy_answers": 3,
            "strikes": 1,
            "disconnects": 0,
        },
        "block_fetching": {
            "late_block_copies": 2,
        },
    }
    prefix = f"{_log_time(logged_at, 3)} node.cpp:2190                  statistics_report_loop ] "
    return f"{prefix}p2p statistics: {json.dumps(report)}\n"


def _relay_line(relay_format: str, kind: str, i: int, stamp: int) -> str:
    if relay_format == "patch":
        return f"RLY {kind} id={i:016x} t={stamp}\n"
    event = {"BRD": "broadcast", "RCV": "received"}[kind]
    return (
        f"{_log_time(0, 3)} node.cpp:5063 process_trx_message ] relay sample {event} {i:040x} {i + 7:040x} at {stamp}\n"
    )


def _make_run(directory: Path, relay_format: str = "patch", first_idle: int = 100) -> Path:
    """
    A finished chain run: blocks 100-109 idle (from `first_idle` on), 110-140 loaded with 1000 tx (block 120 only 500).

    The observer's clock is 20 ms ahead of the witness's and blocks reach it 50 ms after the witness is ready;
    sampled transactions reach relay1 51 ms after colony0 broadcast them, in the measurement patch's `RLY` lines or
    in the p2p_relay_sample logger's lines (which also have them reach the witness 80 ms after). The witness logs
    p2p statistics every 30 s; the reports logged at 90 s and 120 s cover the loaded window (blocks 111-140 are
    logged at 33-120 s), the others carry figures the report must not show.
    """
    roles = {"witness": "WitnessNode0", "observer": "ApiNode0", "colony0": "ApiNode1", "relay1": "ApiNode2"}
    generated = directory / "generated"
    for name in roles.values():
        (generated / name / "logs" / "p2p").mkdir(parents=True)
        (generated / name / "stderr_0.log").write_text("replay\n")
    witness_lines, observer_lines = [], []
    for num in range(first_idle, 141):
        txs = 0 if num < 110 else 500 if num == 120 else 1000
        witness_lines.append(_block_stats(num, txs, 400_000, 0, 1200 if txs else 0, "gen"))
        loaded_delay = 50_000 if txs else 0
        observer_lines.append(
            _block_stats(num, txs, 400_000 + 20_000 + loaded_delay, 400_000 + 20_000 + loaded_delay, 0, "p2p")
        )
    for name, lines in (("WitnessNode0", witness_lines), ("ApiNode0", observer_lines)):
        (generated / name / "stderr_1.log").write_text("".join(lines))
        (generated / name / "stderr.log").symlink_to(generated / name / "stderr_1.log")
    colony_log = "".join(_relay_line(relay_format, "BRD", i, 1_000_000 + i * 1000) for i in range(25))
    relay_log = "".join(_relay_line(relay_format, "RCV", i, 1_051_000 + i * 1000) for i in range(25))
    witness_log = "".join(
        _p2p_statistics(logged_at, 3000, 3000 if 90 <= logged_at <= 120 else 99_000, 12_000)
        for logged_at in (30, 60, 90, 120, 150)
    )
    if relay_format == "sample":
        witness_log += "".join(_relay_line(relay_format, "RCV", i, 1_080_000 + i * 1000) for i in range(25))
    (generated / "ApiNode1" / "logs" / "p2p" / "p2p.log").write_text(colony_log)
    (generated / "ApiNode2" / "logs" / "p2p" / "p2p.log").write_text(relay_log)
    (generated / "WitnessNode0" / "logs" / "p2p" / "p2p.log").write_text(witness_log)

    witness_ticks = [{"1": ["p2p", 0], "2": ["chain", 0]}, {"1": ["p2p", 300], "2": ["chain", 600]}]
    meta = {
        "name": "chain-a-1",
        "label": "a",
        "host": "steem-x",
        "topology": "chain",
        "tpb": 1000,
        "colonies": 1,
        "relays": 1,
        "netem_ms": 0,
        "late_observer_blocks": 0,
        "mix": "default",
        "binaries": {},
        "roles": roles,
        "p2p_parameters": {"given": {}, "unsupported": {}},
        "p2p_loggers": {role: list(p2p_loggers.LOGGERS) for role in roles},
        "first": 100,
        "last": 140,
        "tck": 100,
        "samples": [
            {"t": 1000.0 + 30 * i, "head": 115 + 10 * i, "ticks": {"witness": witness_ticks[i]}} for i in (0, 1)
        ],
        "late_observer": None,
    }
    (directory / "out.json").write_text(json.dumps(meta))
    return directory


@pytest.mark.parametrize("relay_format", ["patch", "sample"])
def test_report_of_a_finished_run(tmp_path: Path, relay_format: str) -> None:
    summary = report.summarize(Run.load(_make_run(tmp_path / "chain-a-1", relay_format)))

    rates = summary["rates"]
    assert rates["blocks"] == 29  # 112-140: the loaded window starts two blocks after the first loaded one
    assert rates["included_tx_s"] == pytest.approx((28 * 1000 + 500) / (3 * 29))
    assert rates["received_tx_s"] == pytest.approx(1200 / 3)
    assert summary["underfilled"]["blocks"] == [(120, 500)]

    observer = summary["offsets"]["observer"]
    assert observer["skew_ms"] == pytest.approx(20)
    assert observer["median_ms"] == pytest.approx(450)
    assert observer["idle_blocks"] == 10
    assert summary["offsets"]["colony0"] is None  # no Block stats from it: nothing to correct

    assert summary["thread_cpu"]["witness"]["p2p"] == pytest.approx(10)
    assert summary["thread_cpu"]["witness"]["TOTAL"] == pytest.approx(30)
    assert summary["relay"]["relay1"]["median_ms"] == pytest.approx(51)
    assert summary["relay"]["relay1"]["n"] == 25
    assert summary["sends"] is None
    assert "relay relay1" in report.format_summary(summary)

    counters = summary["p2p_counters"]
    assert list(counters) == ["witness"]  # the only node logging p2p statistics
    witness = counters["witness"]
    assert witness["reports"] == 2
    assert witness["seconds"] == 60
    assert witness["fetch"]["examined_per_requested"] == pytest.approx(1.0)
    assert witness["fetch"]["scheduling_pct"] == pytest.approx(1.0)
    assert witness["handoff"]["completions_s"] == pytest.approx(rates["received_tx_s"])
    assert witness["handoff"]["max_in_flight"] == 700
    assert witness["handoff"]["mean_in_flight"] == pytest.approx(120)
    assert witness["handoff"]["latency_pct"]["lt500us"] == pytest.approx(50)
    assert witness["send"]["writes_s"] == pytest.approx(20)
    assert witness["send"]["messages_per_write"] == pytest.approx(2.5)
    assert witness["send"]["bytes_per_write"] == pytest.approx(1000)
    assert witness["transaction_requests"]["transactions_per_request"] == pytest.approx(60)
    assert witness["transaction_requests"]["byte_cap_bound_pct"] == pytest.approx(5)
    assert witness["withholding"] == {
        "not_available_answers": 8,
        "busy_answers": 6,
        "strikes": 2,
        "disconnects": 0,
    }
    assert witness["block_fetching"] == {"late_block_copies": 4}
    assert "p2p stats witness" in report.format_summary(summary)
    assert "2 strikes, 0 disconnects for strikes" in report.format_summary(summary)
    assert "block fetching 4 late block copies" in report.format_summary(summary)


def test_a_report_names_the_colonies_with_their_own_mix_or_start(tmp_path: Path) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1")
    meta = json.loads((run_dir / "out.json").read_text())
    meta.update(colonies=2, colony_mixes={"1": "large"}, colony_late_blocks={"1": 15})
    (run_dir / "out.json").write_text(json.dumps(meta))

    header = report.format_summary(report.summarize(Run.load(run_dir))).splitlines()[0]

    assert header.endswith("mix=default colony1.mix=large colony1.late=15")


def test_a_report_names_the_hived_options_of_the_run(tmp_path: Path) -> None:
    run_dir = _make_run(tmp_path / "run")
    _edit_meta(run_dir, hived_options=[["witness", "max-mempool-size", "1G"]])

    text = report.format_summary(report.summarize(Run.load(run_dir)))

    assert "\n   hived option witness: max-mempool-size = 1G\n" in text


def test_an_empty_block_stats_line_is_skipped(tmp_path: Path) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1")
    for name in ("WitnessNode0", "ApiNode0"):
        log = run_dir / "generated" / name / "stderr_1.log"
        lines = log.read_text().splitlines(keepends=True)
        empty = f"{_log_time(3 * 15, 6)} block_flow_control.cpp:127 on_end_of_apply_block ] Block stats:{{}}\n"
        log.write_text("".join([*lines[:15], empty, *lines[15:]]))

    summary = report.summarize(Run.load(run_dir))

    assert summary["rates"]["blocks"] == 29
    assert summary["rates"]["included_tx_s"] == pytest.approx((28 * 1000 + 500) / (3 * 29))
    assert summary["offsets"]["observer"]["idle_blocks"] == 10


def test_relay_samples_of_the_p2p_relay_sample_logger_match_across_nodes(tmp_path: Path) -> None:
    summary = report.summarize(Run.load(_make_run(tmp_path / "chain-a-1", "sample")))

    assert summary["relay"]["relay1"]["median_ms"] == pytest.approx(51)
    assert summary["relay"]["witness"]["median_ms"] == pytest.approx(80)
    assert summary["relay"]["witness"]["n"] == 25
    assert summary["relay_coverage"] == {"nodes": 3, "sampled": 25, "on_every_node": 25}
    assert "25 on every one of them" in report.format_summary(summary)


def _p2p_line(seconds: float, text: str) -> str:
    return f"{_log_time(seconds, 3)} node.cpp:4919 on_connection_closed ] {text}\n"


def _with_oversized_txs(run_dir: Path) -> Path:
    """
    `_make_run`'s run with three oversized transactions from colony0 (one in block 118 4.5 s after its broadcast, one
    in no block, one the node refused) and peer trouble on the witness, inside the loaded window (logged at 33-120 s)
    and outside it.
    """
    p2p_log = run_dir / "generated" / "WitnessNode0" / "logs" / "p2p" / "p2p.log"
    timeout = "Disconnecting peer 10.0.0.2:2002 because they didn't respond to my request for item 00ab"
    p2p_log.write_text(
        p2p_log.read_text()
        + "".join(
            itertools.starmap(
                _p2p_line,
                (
                    (10, "New peer is connected (10.0.0.2:2002), now 1 active peers on 1 hosts (1 IPv4, 0 IPv6)"),
                    (12, "New peer is connected (10.0.0.3:2003), now 2 active peers on 1 hosts (1 IPv4, 0 IPv6)"),
                    (
                        20,
                        "send queue exceeded maximum size of 1048576 bytes (current size 2000000 bytes, 0 of them ...)",
                    ),
                    (
                        50,
                        "send queue exceeded maximum size of 1048576 bytes (current size 1500000 bytes, 0 of them ...)",
                    ),
                    (60.0, timeout),  # hived logs it to the p2p logger and to the sync logger
                    (60.2, timeout),
                    (70, "Removed 4 items from the list to fetch due to expiration time."),
                    (75, "Removed 2 items from the list to fetch due to expiration time."),
                    (80, "Peer connection closing (10.0.0.2:2002), now 1 active peers on 1 hosts (1 IPv4, 0 IPv6)"),
                    (80.1, "Remote peer 10.0.0.2:2002 closed their connection to us"),
                    (85, "Peer connection closing (10.0.0.9:41000), now 1 active peers on 1 hosts (1 IPv4, 0 IPv6)"),
                    (85.1, "Remote peer 10.0.0.9:41000 closed their connection to us"),
                    (130, "Remote peer 10.0.0.3:2003 closed their connection to us"),  # the run's end closing it
                ),
            )
        )
    )
    broadcast = {"account": "initminer", "broadcast_s": 0.05}
    _edit_meta(
        run_dir,
        oversized_txs=3,
        oversized_tx_bytes=1_400_000,
        oversized={
            "colony": "colony0",
            "path": ["colony0", "relay1", "witness"],
            "maximum_block_size": 2097152,
            "transactions": [
                {
                    **broadcast,
                    "index": 0,
                    "id": "aa" * 20,
                    "bytes": 1_400_000,
                    "broadcast_block": 115,
                    "broadcast_chain_time": 1000.0,
                    "error": None,
                    "block": 118,
                    "block_time": 1004.5,
                },
                {
                    **broadcast,
                    "index": 1,
                    "id": "bb" * 20,
                    "bytes": 1_400_000,
                    "broadcast_block": 118,
                    "broadcast_chain_time": 1009.0,
                    "error": None,
                    "block": None,
                },
                {
                    **broadcast,
                    "index": 2,
                    "id": "cc" * 20,
                    "bytes": 1_400_000,
                    "broadcast_block": 121,
                    "broadcast_chain_time": 1018.0,
                    "error": "network_broadcast_api.broadcast_transaction on http://127.0.0.1:8090 failed: not enough RC",
                    "block": None,
                },
            ],
        },
    )
    return run_dir


def test_a_report_gives_each_oversized_transactions_block_and_the_peer_trouble_on_its_way(tmp_path: Path) -> None:
    summary = report.summarize(Run.load(_with_oversized_txs(_make_run(tmp_path / "run"))))

    oversized = summary["oversized"]
    assert [(tx["index"], tx["block"], tx["included_after_s"]) for tx in oversized["transactions"]] == [
        (0, 118, pytest.approx(4.5)),
        (1, None, None),
        (2, None, None),
    ]
    assert oversized["included"] == 1
    assert oversized["transactions"][2]["error"].endswith("not enough RC")
    witness = {"disconnects": 1, "request_timeouts": 1, "items_expired": 6, "send_queue_exceeded": 1}
    assert summary["peer_trouble"]["witness"] == witness
    assert summary["peer_trouble"]["observer"] == dict.fromkeys(witness, 0)
    assert summary["peer_trouble"]["relay1"] is None  # no Block stats to place the loaded window on its clock
    assert oversized["path_trouble"] == {"colony0": None, "relay1": None, "witness": witness}

    text = report.format_summary(summary)
    assert "   oversized txs: 1/3 included, from colony0 -> relay1 -> witness (maximum_block_size 2097152)" in text
    assert f"oversized tx 0 1400000 B {'aa' * 20} broadcast at block 115: in block 118, 4.5 s after" in text
    assert f"oversized tx 1 1400000 B {'bb' * 20} broadcast at block 118: NOT INCLUDED by the run's end" in text
    assert (
        "broadcast at block 121: NOT BROADCAST: network_broadcast_api.broadcast_transaction on http://127.0.0.1:8090 failed"
        in text
    )
    expected = "1 disconnects, 1 request timeouts, 6 expired fetches, 1 send queue overflows"
    assert f"   oversized path witness    {expected}" in text
    assert f"   peer trouble witness    {expected}" in text
    assert "peer trouble observer" not in text

    rows = {line[:40].strip(): line[40:].split() for line in report.format_comparison([summary]).splitlines()}
    assert rows["oversized txs included"] == ["1.0", "(1)"]
    assert rows["slowest oversized tx inclusion s"] == ["4.5", "(4)"]
    assert rows["peer send queue exceeded (all nodes)"] == ["1.0", "(1)"]


def test_a_run_without_oversized_transactions_or_peer_trouble_says_so(tmp_path: Path) -> None:
    summary = report.summarize(Run.load(_make_run(tmp_path / "run")))

    assert summary["oversized"] is None
    text = report.format_summary(summary)
    assert "   peer trouble: none over the loaded window" in text
    assert "oversized" not in text
    assert not any(row.startswith("oversized") for row in report.format_comparison([summary]).splitlines())


def _fast_confirm_line(seconds: float, witness: str, num: int) -> str:
    prefix = f"{_log_time(seconds, 6)} database.cpp:3083 process_fast_confirm_transaction ] "
    return f"{prefix}Accepted fast-confirm from witness {witness} for block #{num} ({num:08x}{'0' * 32})\n"


def test_fast_confirms_and_irreversibility_lag_per_node(tmp_path: Path) -> None:
    """
    The witness accepts its own fast-confirms (two witnesses per block) 100 ms after logging each block; the observer,
    whose clock is 20 ms ahead, accepts them 30 ms later on the witness's clock, except witness-0's of blocks 130 and
    131, never, and initminer's of block 130, 1.08 s late. Its irreversible block is one behind each block it applies,
    four behind at block 125.
    """
    run_dir = _make_run(tmp_path / "chain-a-1")
    generated = run_dir / "generated"
    blocks = range(100, 141)
    witness_log = [_fast_confirm_line(3 * (n - 100) + 0.1, w, n) for n in blocks for w in ("initminer", "witness-0")]
    observer_log = [
        _fast_confirm_line(3 * (n - 100) + 0.15, w, n)
        for n in blocks
        for w in ("initminer", "witness-0")
        if n != 130 and (n, w) != (131, "witness-0")
    ]
    observer_log.append(_fast_confirm_line(3 * 30 + 1.2, "initminer", 130))  # 1.1 s late
    (generated / "WitnessNode0" / "stderr_2.log").write_text("".join(witness_log))
    (generated / "ApiNode0" / "stderr_2.log").write_text("".join(observer_log))
    (generated / "ApiNode1" / "stderr_2.log").write_text("".join(witness_log[:30]))  # blocks 100-114 only
    observer_stats = generated / "ApiNode0" / "stderr_1.log"
    lines = []
    for line in observer_stats.read_text().splitlines(keepends=True):
        prefix, stats = line.split("Block stats:")
        report_ = json.loads(stats)
        report_["lib"] = report_["num"] - (4 if report_["num"] == 125 else 1)
        lines.append(f"{prefix}Block stats:{json.dumps(report_)}\n")
    observer_stats.write_text("".join(lines))

    summary = report.summarize(Run.load(run_dir))

    fast_confirms = summary["fast_confirms"]
    assert fast_confirms["witness"] == {
        "produced": 58,  # blocks 112-140 of the loaded window
        "accepted": 58,
        "accepted_pct": pytest.approx(100),
        "median_ms": pytest.approx(0),
        "max_ms": pytest.approx(0),
    }
    observer = fast_confirms["observer"]
    assert observer["accepted"] == 56
    assert observer["median_ms"] == pytest.approx(30, abs=0.01)
    assert observer["max_ms"] == pytest.approx(1080, abs=0.01)
    colony = fast_confirms["colony0"]
    assert (colony["accepted"], colony["median_ms"]) == (6, None)  # 112-114; no Block stats to correct its skew by
    assert fast_confirms["relay1"]["accepted_pct"] == 0
    assert summary["irreversibility_lag"] == {"observer": {"blocks": 29, "median": 1, "max": 4}}
    text = report.format_summary(summary)
    assert "fast-confirms observer   56/58 accepted (96.6%)" in text
    assert "head-LIB observer   median 1 max 4 over 29 blocks" in text
    comparison = report.format_comparison([summary])
    assert "fewest fast-confirms accepted %" in comparison
    assert "largest head-LIB" in comparison


def test_a_run_of_a_build_without_the_p2p_loggers_reports_no_counters(tmp_path: Path) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1")
    (run_dir / "generated" / "WitnessNode0" / "logs" / "p2p" / "p2p.log").write_text("")
    meta = json.loads((run_dir / "out.json").read_text())
    del meta["p2p_loggers"]  # recorded by drivers that know the loggers only
    (run_dir / "out.json").write_text(json.dumps(meta))

    summary = report.summarize(Run.load(run_dir))

    assert summary["p2p_counters"] == {}
    assert summary["relay"]["relay1"]["median_ms"] == pytest.approx(51)
    assert "p2p_stats enabled on no node" in report.format_summary(summary)


def test_every_hourly_segment_of_the_p2p_log_is_read_once_in_time_order(tmp_path: Path) -> None:
    node_dir = tmp_path / "WitnessNode0"
    p2p_dir = node_dir / "logs" / "p2p"
    p2p_dir.mkdir(parents=True)
    (node_dir / "stderr_0.log").write_text("replay\n")
    first, second = p2p_dir / "p2p.log.20261120T000000", p2p_dir / "p2p.log.20261120T010000"
    second.write_text(
        _p2p_statistics(60, 3000, 3000, 12_000)
        + "".join(_relay_line("sample", "RCV", i, 2_000_000 + i) for i in range(10, 20))
    )
    first.write_text(
        _p2p_statistics(30, 3000, 3000, 12_000)
        + "".join(_relay_line("sample", "BRD", i, 1_000_000 + i) for i in range(10))
    )
    shutil.copyfile(second, p2p_dir / "p2p.log")

    samples = node_logs.relay_samples(node_dir)
    reports = node_logs.p2p_statistics(node_dir)

    assert node_logs.log_files(node_dir) == [node_dir / "stderr_0.log", first, second]
    assert samples == {
        **{f"{i:040x}": {"BRD": 1_000_000 + i} for i in range(10)},
        **{f"{i:040x}": {"RCV": 2_000_000 + i} for i in range(10, 20)},
    }
    assert [r["log_time"] - reports[0]["log_time"] for r in reports] == [0, 30]


def test_a_p2p_log_newer_than_its_rotated_segments_is_read_after_them(tmp_path: Path) -> None:
    p2p_dir = tmp_path / "logs" / "p2p"
    p2p_dir.mkdir(parents=True)
    (p2p_dir / "p2p.log.20261120T000000").write_text(_p2p_statistics(30, 3000, 3000, 12_000))
    (p2p_dir / "p2p.log").write_text(_p2p_statistics(60, 3000, 3000, 12_000))

    reports = node_logs.p2p_statistics(tmp_path)

    assert [r["log_time"] - reports[0]["log_time"] for r in reports] == [0, 30]


def test_a_p2p_log_copied_from_a_run_segment_behind_the_replay_segment_is_read_once(tmp_path: Path) -> None:
    p2p_dir = tmp_path / "logs" / "p2p"
    p2p_dir.mkdir(parents=True)
    run, replay = p2p_dir / "p2p.log.20261119T230000", p2p_dir / "p2p.log.20261120T210000"
    run.write_text(_p2p_statistics(30, 3000, 3000, 12_000) + _p2p_statistics(60, 3000, 3000, 12_000))
    replay.write_text("replay on the real clock\n")
    shutil.copyfile(run, p2p_dir / "p2p.log")

    reports = node_logs.p2p_statistics(tmp_path)

    assert node_logs.log_files(tmp_path) == [run, replay]
    assert [r["log_time"] - reports[0]["log_time"] for r in reports] == [0, 30]


def test_p2p_loggers_are_enabled_only_where_the_binary_has_them(tmp_path: Path) -> None:
    current, older = tmp_path / "hived-current", tmp_path / "hived-older"
    current.write_bytes(b"\x7fELF\0p2p\0p2p_stats\0relay sample\0p2p_relay_sample\0sync\0")
    older.write_bytes(b"\x7fELF\0p2p\0sync\0p2p_stats_unrelated\0")
    assert p2p_loggers.binary_loggers(current) == ["p2p_stats", "p2p_relay_sample"]
    assert p2p_loggers.binary_loggers(older) == []

    default = '{"name":"default","level":"info","appender":"stderr"} {"name":"p2p","level":"info","appender":"p2p"}'
    config = tmp_path / "config.ini"
    config.write_text(
        f"p2p-endpoint = 127.0.0.1:2001\nlog-logger = {p2p_loggers.with_loggers(default, ['p2p_stats'])}\n"
    )
    p2p_loggers.verify_config(config, ["p2p_stats"])
    with pytest.raises(p2p_loggers.P2pLoggersError):
        p2p_loggers.verify_config(config, ["p2p_stats", "p2p_relay_sample"])
    config.write_text(f"log-logger = {default}\n")
    p2p_loggers.verify_config(config, [])


def test_the_default_logger_goes_to_debug_for_the_fast_confirms() -> None:
    default = '{"name":"default","level":"info","appender":"stderr"} {"name":"p2p","level":"info","appender":"p2p"}'

    assert p2p_loggers.with_debug_default(default) == (
        '{"name":"default","level":"debug","appender":"stderr"} {"name":"p2p","level":"info","appender":"p2p"}'
    )
    assert p2p_loggers.with_debug_default(None) == '{"name":"default","appender":"stderr","level":"debug"}'


def test_comparison_groups_runs_by_label(tmp_path: Path) -> None:
    first = report.summarize(Run.load(_make_run(tmp_path / "a1")))
    second = dict(report.summarize(Run.load(_make_run(tmp_path / "b1"))), label="b")

    table = report.format_comparison([first, second])

    header, *rows = table.splitlines()
    assert header.split() == ["metric", "a", "b"]
    assert any(row.startswith("relay1 relay median ms") and row.count("51.0") == 2 for row in rows)
    assert any(row.startswith("witness fetch examined/requested") and row.count("1.0") == 2 for row in rows)
    assert any(row.startswith("witness send messages/write") and row.count("2.5") == 2 for row in rows)


def _edit_meta(run_dir: Path, **changes: Any) -> None:
    meta = json.loads((run_dir / "out.json").read_text())
    (run_dir / "out.json").write_text(json.dumps({**meta, **changes}))


@pytest.mark.parametrize(
    ("changes", "short", "late_start"),
    [
        ({}, False, False),  # recorded before the window was checked: no expectation
        ({"blocks": 31, "colony_start_block": 109}, False, False),  # 29 blocks measured after the 2-block ramp
        ({"blocks": 40, "colony_start_block": 109}, True, False),  # the colonies loaded fewer blocks than asked
        ({"blocks": 31, "colony_start_block": 100}, True, True),  # the witness was at the start block: late start
    ],
)
def test_a_short_loaded_window_is_flagged(
    tmp_path: Path, changes: dict[str, Any], short: bool, late_start: bool
) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1")
    _edit_meta(run_dir, **changes)

    summary = report.summarize(Run.load(run_dir))

    window = summary["window"]
    assert window["loaded_blocks"] == 29
    assert window["short"] is short
    assert window["late_start"] is late_start
    text = report.format_summary(summary)
    assert ("SHORT WINDOW" in text) is short
    assert ("started late" in text) is late_start


def _with_host_ticks(run_dir: Path, host_busy: list[int], own: list[int]) -> Path:
    """Samples every 30 s from head 105 (before the loaded window) on, with the given host and driver tree ticks."""
    samples = [
        {"t": 1000.0 + 30 * i, "head": 105 + 10 * i, "ticks": {}, "host_busy": busy, "own": tree}
        for i, (busy, tree) in enumerate(zip(host_busy, own, strict=True))
    ]
    _edit_meta(run_dir, samples=samples, nproc=48)
    return run_dir


# tck 100, 30 s per sample: 3000 ticks are one core; the driver's tree uses 2 cores; what the host did before the
# window (head 105 -> 115) is left out
_QUIET_HOST = [0, 900_000, 909_000, 918_000]  # 3 cores busy: 1 outside the run
_BUSY_HOST = [0, 900_000, 909_000, 942_000]  # then 11: 9 outside the run, 5 on average over the window
_OWN = [0, 6000, 12_000, 18_000]


@pytest.mark.parametrize(
    ("host_busy", "other", "peak", "busy"),
    [(_QUIET_HOST, 1.0, 1.0, False), (_BUSY_HOST, 5.0, 9.0, True)],
)
def test_cores_busy_outside_the_run_over_the_loaded_window_flag_a_busy_host(
    tmp_path: Path, host_busy: list[int], other: float, peak: float, busy: bool
) -> None:
    run_dir = _with_host_ticks(_make_run(tmp_path / "chain-a-1"), host_busy, _OWN)

    summary = report.summarize(Run.load(run_dir))

    load = summary["host_load"]
    assert load["other_busy_cores"] == pytest.approx(other)
    assert load["max_other_busy_cores"] == pytest.approx(peak)
    assert load["run_cores"] == pytest.approx(2.0)
    assert load["host_busy_cores"] == pytest.approx(other + 2.0)
    assert load["nproc"] == 48
    assert load["seconds"] == pytest.approx(60)
    assert load["busy"] is busy
    text = report.format_summary(summary)
    assert f"host: {other:.1f} cores busy outside the run (max {peak:.1f}" in text
    assert ("BUSY HOST" in text) is busy


def test_the_busy_host_threshold_is_an_option_of_report(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    run_dir = _with_host_ticks(_make_run(tmp_path / "chain-a-1"), _BUSY_HOST, _OWN)

    assert cli.main(["report", str(run_dir)]) == 0
    assert "BUSY HOST: 5.0 cores busy outside the run, over 4;" in capsys.readouterr().out
    assert cli.main(["report", "--busy-cores", "6", str(run_dir)]) == 0
    assert "BUSY HOST" not in capsys.readouterr().out
    assert cli.main(["report", "--json", str(run_dir)]) == 0
    load = json.loads(capsys.readouterr().out)["host_load"]
    assert load["busy"] is True
    assert load["other_busy_cores"] == pytest.approx(5.0)


def test_a_run_recorded_without_host_ticks_is_never_busy(tmp_path: Path) -> None:
    summary = report.summarize(Run.load(_make_run(tmp_path / "chain-a-1")), busy_cores=0)

    assert summary["host_load"] is None
    text = report.format_summary(summary)
    assert "BUSY HOST" not in text
    assert "host: no host CPU in the samples" in text


def test_comparison_counts_busy_runs_and_gives_the_mean_without_them(tmp_path: Path) -> None:
    summaries = [
        dict(report.summarize(Run.load(_with_host_ticks(_make_run(tmp_path / name), host, _OWN))), label=label)
        for name, label, host in (("a1", "a", _QUIET_HOST), ("a2", "a", _BUSY_HOST), ("b1", "b", _QUIET_HOST))
    ]
    summaries.append(dict(report.summarize(Run.load(_make_run(tmp_path / "b2"))), label="b"))  # no host ticks

    rows = {line[:40].strip(): line[40:].split() for line in report.format_comparison(summaries).splitlines()}

    assert rows["busy host runs"] == ["0.5", "quiet", "0.0", "(0/1*)", "0.0", "quiet", "0.0", "(0/0)"]
    assert rows["cores busy outside the run"] == ["3.0", "quiet", "1.0", "(1/5*)", "1.0", "quiet", "1.0", "(1)"]
    assert rows["observer corrected offset median ms"][:3] == ["450.0", "quiet", "450.0"]


def test_host_and_process_tree_ticks_from_proc(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    # user nice system idle iowait irq softirq steal guest guest_nice
    (tmp_path / "stat").write_text(
        "cpu  100 20 30 5000 400 6 7 8 90 9\ncpu0 50 10 15 2500 200 3 3 4 45 4\ncpu1 50 10 15 2500 200 3 4 4 45 5\n"
        "intr 12345\n"
    )
    # the driver (10), a node it started (11) and that node's child (12); 13 is not of the run
    for pid, ppid in ((10, 1), (11, 10), (12, 11), (13, 1)):
        (tmp_path / str(pid)).mkdir()
        fields = ["S", str(ppid), *["0"] * 9, str(pid), "1", "2", "3", *["0"] * 30]
        (tmp_path / str(pid) / "stat").write_text(f"{pid} (hived x) {' '.join(fields)}\n")
    monkeypatch.setattr(procfs, "_PROC", tmp_path)

    assert procfs.host_busy_ticks() == 100 + 20 + 30 + 6 + 7 + 8
    assert procfs.cpu_count() == 2
    assert procfs.tree_ticks(10) == (10 + 6) + (11 + 6) + (12 + 6)
    assert procfs.tree_ticks(13) == 13 + 6


def test_a_series_counts_an_unreportable_run_as_failed_and_compares_the_rest(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    block_log = tmp_path / "block_log"
    block_log.mkdir()
    (block_log / "alternate-chain-spec.json").write_text("{}")
    builds = []
    for label in ("a", "b"):
        hived = tmp_path / f"hived-{label}"
        hived.write_text("#!/bin/sh\n")
        hived.chmod(0o755)
        builds += ["--build", f"{label}={hived}"]
    executed = []

    def execute_run(spec: RunSpec, *_: object) -> int:
        executed.append(spec.name)
        run_dir = _make_run(tmp_path / "runs" / spec.name)
        # the colonies of s-b-1 started after the measured window: the witness produced no loaded block
        _edit_meta(run_dir, name=spec.name, label=spec.label, **({"first": 139} if spec.name == "s-b-1" else {}))
        return 0

    monkeypatch.setattr(cli, "execute_run", execute_run)
    monkeypatch.setattr(cli, "find_tools", lambda *_: {})
    monkeypatch.setattr(cli, "HostLock", contextlib.nullcontext)

    exit_code = cli.main([
        *("ab", "s", "--block-log", str(block_log), "--out-root", str(tmp_path / "runs"), "--tpb", "1000"),
        *("--image", "test-image", "--reps", "2", *builds),
    ])

    assert exit_code == 1
    assert executed == ["s-a-1", "s-b-1", "s-a-2", "s-b-2"]
    out, err = capsys.readouterr()
    assert "s-b-1: no report: s-b-1: the witness produced no loaded blocks after the ramp" in err
    assert [line.split()[1] for line in out.splitlines() if line.startswith("== ")] == ["s-a-1", "s-a-2", "s-b-2"]
    loaded_row = next(line for line in out.splitlines() if line.startswith("loaded blocks"))
    assert loaded_row.split()[2:] == ["29.0", "(29/29)", "29.0", "(29)"]


def _fixture(directory: Path) -> Path:
    directory.mkdir()
    (directory / "block_log_part.0001").write_bytes(b"blocks 1-1000")
    (directory / "block_log_part.0001.artifacts").write_bytes(b"index")
    (directory / "alternate-chain-spec.json").write_text('{"genesis_time": 1}')
    return directory


def test_a_changed_binary_fixture_or_state_configuration_gets_another_template_key(tmp_path: Path) -> None:
    hived, fixture = tmp_path / "hived", _fixture(tmp_path / "block_log")
    hived.write_bytes(b"build 1")

    def key(plugins: tuple[str, ...] = ("chain", "p2p", "witness"), shared_file_size: str = "4G") -> str:
        return replay_template.template_key(
            hived, replay_template.fixture_digest(fixture), plugins, shared_file_size, None
        )

    original = key()
    assert key(("witness", "chain", "p2p")) == original  # the plugins' order changes no state
    (fixture / "block_log_part.0001.artifacts").write_bytes(b"regenerated index")
    assert key() == original

    assert key(("chain", "p2p", "witness", "colony")) != original
    assert key(shared_file_size="8G") != original
    hived.write_bytes(b"build 2, rebuilt in place")
    rebuilt = key()
    assert rebuilt != original
    (fixture / "alternate-chain-spec.json").write_text('{"genesis_time": 2}')
    respecified = key()
    assert respecified not in {original, rebuilt}
    (fixture / "block_log_part.0001").write_bytes(b"blocks 1-1001")
    assert key() not in {original, rebuilt, respecified}


def test_a_saved_template_is_found_copied_sparse_and_pruned_least_recently_used_first(tmp_path: Path) -> None:
    store = replay_template.TemplateStore(tmp_path / "templates")
    state = tmp_path / "node" / "blockchain"
    (state / "comments-rocksdb-storage").mkdir(parents=True)
    (state / "comments-rocksdb-storage" / "CURRENT").write_text("MANIFEST-1\n")
    with (state / "shared_memory.bin").open("wb") as shared_memory:
        shared_memory.truncate(256 << 20)
        shared_memory.write(b"state")

    assert store.find("a") is None
    store.save("a", state, {"replayed_by": "witness"})
    template = store.find("a")
    assert template is not None
    copy = tmp_path / "other-node" / "blockchain"
    copy.parent.mkdir()
    replay_template.copy_state(template, copy)
    assert (copy / "comments-rocksdb-storage" / "CURRENT").read_text() == "MANIFEST-1\n"
    assert (copy / "shared_memory.bin").stat().st_size == 256 << 20
    assert (copy / "shared_memory.bin").stat().st_blocks * 512 < 16 << 20  # the holes stayed holes

    for key in ("b", "c"):
        store.save(key, state, {})
    (tmp_path / "templates" / ".partial-d").mkdir()  # left by a run killed while saving
    store.find("a")  # used last: kept before b and c
    assert store.prune(keep=2, protect=["b"]) == ["c"]
    assert sorted(path.name for path in (tmp_path / "templates").iterdir()) == ["a", "b"]
    assert store.find("c") is None


@pytest.mark.parametrize(
    ("first_idle", "late_observer_blocks", "observer_flagged"),
    [(100, 0, False), (104, 0, True), (104, 3, False)],  # 10 idle blocks; 6; 6, but the observer joins late
)
def test_the_idle_blocks_behind_each_skew_are_reported_and_too_few_flagged(
    tmp_path: Path, first_idle: int, late_observer_blocks: int, observer_flagged: bool
) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1", first_idle=first_idle)
    _edit_meta(run_dir, late_observer_blocks=late_observer_blocks)

    summary = report.summarize(Run.load(run_dir))

    idle = summary["skew_idle_blocks"]
    assert idle["per_node"]["observer"] == 110 - first_idle
    assert summary["offsets"]["observer"]["idle_blocks"] == 110 - first_idle
    assert ("observer" in idle["few"]) is observer_flagged
    assert idle["few"] == sorted(["colony0", "relay1", *(["observer"] if observer_flagged else [])])
    few_line = next(line for line in report.format_summary(summary).splitlines() if "FEW IDLE BLOCKS" in line)
    assert (f"observer {110 - first_idle}" in few_line) is observer_flagged
    assert f"wants {STABLE_IDLE_BLOCKS}" in few_line


def test_a_report_shows_the_phase_timings_and_which_replay_templates_were_reused(tmp_path: Path) -> None:
    run_dir = _make_run(tmp_path / "chain-a-1")
    timings = {"create_s": 3, "state_s": 23.5, "start_to_live_s": 10.9, "live_to_end_s": 117, "close_s": 1.2}
    templates = {"k1": {"reused": True, "roles": ["witness"]}, "k2": {"reused": False, "roles": ["colony0"]}}
    replay = {"templates": templates, "replayed": ["colony0"], "replay_s": 21.0, "copy_s": 1.5, "state_s": 23.5}
    _edit_meta(run_dir, timings={**timings, "total_s": 156}, replay=replay)

    text = report.format_summary(report.summarize(Run.load(run_dir)))

    assert (
        "driver 156 s: state 23.5 s (replay templates reused 1/2, replayed on colony0 21.0 s, copied into nodes "
        "1.5 s), start to live 10.9 s, live to end 117 s, close 1.2 s"
    ) in text
    _edit_meta(run_dir, replay={**replay, "templates": None})
    assert "replayed on every node in parallel 21.0 s" in report.format_summary(report.summarize(Run.load(run_dir)))


@pytest.mark.parametrize(("flags", "templates"), [([], str(TEMPLATE_ROOT)), (["--fresh-replay"], "")])
def test_runs_reuse_replay_templates_unless_asked_for_a_fresh_replay(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, flags: list[str], templates: str
) -> None:
    block_log = _fixture(tmp_path / "block_log")
    hived = tmp_path / "hived"
    hived.write_text("#!/bin/sh\n")
    hived.chmod(0o755)
    specs: list[RunSpec] = []

    def execute_run(spec: RunSpec, *_: object) -> int:
        specs.append(spec)
        return 1

    monkeypatch.setattr(cli, "execute_run", execute_run)
    monkeypatch.setattr(cli, "find_tools", lambda *_: {})
    monkeypatch.setattr(cli, "HostLock", contextlib.nullcontext)

    cli.main([
        *("run", "r", "--block-log", str(block_log), "--out-root", str(tmp_path / "runs"), "--tpb", "1000"),
        *("--hived", str(hived), "--image", "test-image", *flags),
    ])

    assert [spec.replay_templates for spec in specs] == [templates]
    assert specs[0].colony_start_delay == 12


def test_a_preset_sets_the_flood_load_and_a_labelled_hived_option_only_its_builds_runs(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    block_log = _fixture(tmp_path / "block_log")
    hived = tmp_path / "hived"
    hived.write_text("#!/bin/sh\n")
    hived.chmod(0o755)
    specs: list[RunSpec] = []

    def execute_run(spec: RunSpec, *_: object) -> int:
        specs.append(spec)
        return 1

    monkeypatch.setattr(cli, "execute_run", execute_run)
    monkeypatch.setattr(cli, "find_tools", lambda *_: {})
    monkeypatch.setattr(cli, "HostLock", contextlib.nullcontext)
    common = ["--block-log", str(block_log), "--out-root", str(tmp_path / "runs"), "--image", "test-image"]
    builds = ["--build", f"gate={hived}", "--build", f"nogate={hived}", "--reps", "1"]

    cli.main([
        *("ab", "flood", *common, *builds, "--preset", "flood-ch24", "--blocks", "20"),
        *("--hived-option", "nogate:all=p2p-transaction-fetch-gate-threshold=0"),
        *("--hived-option", 'relay1=log-logger={"name":"p2p","level":"debug","appender":"p2p"}'),
    ])

    assert [(s.label, s.topology, s.relays, s.colonies, s.tpb, s.blocks) for s in specs] == [
        ("gate", "chain", 1, 24, 360000, 20),
        ("nogate", "chain", 1, 24, 360000, 20),
    ]
    p2p_debug = ["relay1", "log-logger", '{"name":"p2p","level":"debug","appender":"p2p"}']
    assert specs[0].hived_options == [p2p_debug]
    assert specs[1].hived_options == [["all", "p2p-transaction-fetch-gate-threshold", "0"], p2p_debug]

    exit_code = cli.main([
        *("run", "r", *common, "--hived", str(hived), "--tpb", "10", "--hived-option", "b:all=max-mempool-size=1G")
    ])
    assert exit_code == 1
    assert "--hived-option for b: no build has that label" in capsys.readouterr().err
    assert cli.main(["run", "r", *common, "--hived", str(hived)]) == 1
    assert "--tpb or a --preset is required" in capsys.readouterr().err


@pytest.mark.parametrize(
    ("flags", "expected"),
    [
        ([], (0, 1_400_000)),
        (["--oversized-txs", "3"], (3, 1_400_000)),
        (["--oversized-txs", "2@2000000"], (2, 2_000_000)),
    ],
)
def test_oversized_transactions_are_a_count_and_a_size_of_the_run(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, flags: list[str], expected: tuple[int, int]
) -> None:
    block_log = _fixture(tmp_path / "block_log")
    hived = tmp_path / "hived"
    hived.write_text("#!/bin/sh\n")
    hived.chmod(0o755)
    specs: list[RunSpec] = []

    def execute_run(spec: RunSpec, *_: object) -> int:
        specs.append(spec)
        return 1

    monkeypatch.setattr(cli, "execute_run", execute_run)
    monkeypatch.setattr(cli, "find_tools", lambda *_: {})
    monkeypatch.setattr(cli, "HostLock", contextlib.nullcontext)

    cli.main([
        *("run", "r", "--block-log", str(block_log), "--out-root", str(tmp_path / "runs"), "--preset", "flood-c48"),
        *("--hived", str(hived), "--image", "test-image", *flags),
    ])

    assert [(spec.oversized_txs, spec.oversized_tx_bytes) for spec in specs] == [expected]
    assert specs[0].oversized_tx_blocks() == [5 + 3 * i for i in range(expected[0])]
    assert not expected[0] or specs[0].oversized_tx_colony() == "colony0"


@pytest.mark.parametrize("value", ["3@1.5M", "many"])
def test_an_oversized_transaction_option_out_of_shape_is_refused(
    capsys: pytest.CaptureFixture[str], value: str
) -> None:
    with pytest.raises(SystemExit):
        cli.main(["run", "r", "--block-log", "/b", "--hived", "/h", "--tpb", "10", "--oversized-txs", value])

    assert f"expected N[@SIZE] (SIZE in bytes), got {value!r}" in capsys.readouterr().err


def test_an_oversized_transaction_a_send_queue_holds_is_refused(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    hived = tmp_path / "hived"
    hived.write_text("#!/bin/sh\n")
    hived.chmod(0o755)
    monkeypatch.setattr(cli, "find_tools", lambda *_: {})
    monkeypatch.setattr(cli, "HostLock", contextlib.nullcontext)

    exit_code = cli.main([
        *("run", "r", "--block-log", str(_fixture(tmp_path / "block_log")), "--out-root", str(tmp_path / "runs")),
        *("--hived", str(hived), "--image", "test-image", "--tpb", "10", "--oversized-txs", "1@1048576"),
    ])

    assert exit_code == 1
    assert "an oversized transaction takes more than 1048576 and at most 2096896 bytes" in capsys.readouterr().err


def _spec(**changes: Any) -> RunSpec:
    fields: dict[str, Any] = {
        "name": "r",
        "host": "h",
        "label": "",
        "out_dir": "/o",
        "block_log": "/b",
        "hived": "/h",
        "tpb": 10,
        "blocks": 5,
        "topology": "strict",
    }
    return RunSpec(**{**fields, **changes})


def test_topologies_wire_every_node_by_role() -> None:
    star = topology.wire(_spec(topology="strict", colonies=2))
    chain = topology.wire(_spec(topology="chain", relays=2))

    assert star.links == [("witness", "colony0"), ("witness", "colony1"), ("observer", "witness")]
    assert star.max_connections == {"observer": 1, "colony0": 1, "colony1": 1}
    assert chain.links == [
        ("relay1", "colony0"),
        ("relay2", "relay1"),
        ("witness", "relay2"),
        ("observer", "witness"),
    ]
    assert chain.max_connections == {"colony0": 1, "relay1": 2, "relay2": 2, "witness": 2, "observer": 1}


def test_a_chain_takes_every_colony_into_its_first_hop() -> None:
    relayed = topology.wire(_spec(topology="chain", colonies=2, relays=1))
    direct = topology.wire(_spec(topology="chain", colonies=3))

    assert relayed.links == [
        ("relay1", "colony0"),
        ("relay1", "colony1"),
        ("witness", "relay1"),
        ("observer", "witness"),
    ]
    assert relayed.max_connections == {"colony0": 1, "colony1": 1, "relay1": 3, "witness": 2, "observer": 1}
    assert direct.links == [
        ("witness", "colony0"),
        ("witness", "colony1"),
        ("witness", "colony2"),
        ("observer", "witness"),
    ]
    assert direct.max_connections["witness"] == 4


def test_a_transaction_crosses_the_fewest_seed_links_from_its_colony_to_the_witness() -> None:
    assert topology.wire(_spec(topology="chain", relays=2)).path("colony0", "witness") == [
        "colony0",
        "relay1",
        "relay2",
        "witness",
    ]
    assert topology.wire(_spec(topology="strict", colonies=3)).path("colony2", "witness") == ["colony2", "witness"]
    assert topology.wire(_spec(topology="diamond", relays=2)).path("colony0", "observer") == [
        "colony0",
        "witness",
        "relay1",
        "observer",
    ]
    with pytest.raises(ValueError, match="no seed links lead from colony0 to relay9"):
        topology.wire(_spec(topology="mesh")).path("colony0", "relay9")


def test_a_diamond_reaches_the_observer_through_every_relay() -> None:
    diamond = topology.wire(_spec(topology="diamond", colonies=2, relays=2))

    assert diamond.links == [
        ("witness", "colony0"),
        ("witness", "colony1"),
        ("observer", "relay1"),
        ("observer", "relay2"),
        ("relay1", "witness"),
        ("relay2", "witness"),
    ]
    assert diamond.max_connections == {"observer": 2, "colony0": 1, "colony1": 1, "relay1": 3, "relay2": 3}
    roles = ["witness", "observer", "colony0", "colony1", "relay1", "relay2"]
    assert diamond.start_waves(roles) == [["colony0", "colony1"], ["witness"], ["relay1", "relay2"], ["observer"]]


@pytest.mark.parametrize(
    ("changes", "roles", "waves"),
    [
        (
            {"topology": "strict", "colonies": 2},
            ["witness", "observer", "colony0", "colony1"],
            [["colony0", "colony1"], ["witness"], ["observer"]],
        ),
        (
            {"topology": "strict", "colonies": 2},
            ["witness", "colony0", "colony1"],
            [["colony0", "colony1"], ["witness"]],
        ),
        ({"topology": "mesh"}, ["witness", "observer", "colony0"], [["witness"], ["observer", "colony0"]]),
        (
            {"topology": "chain", "relays": 2},
            ["witness", "observer", "colony0", "relay1", "relay2"],
            [["colony0"], ["relay1"], ["relay2"], ["witness"], ["observer"]],
        ),
    ],
)
def test_nodes_start_one_wave_after_their_seeds(changes: dict[str, Any], roles: list[str], waves: list[Any]) -> None:
    # the driver of each host of a two-host run waves every role of the run and starts its own in their wave
    assert topology.wire(_spec(**changes)).start_waves(roles) == waves


def test_a_two_host_run_splits_its_roles_between_the_hosts() -> None:
    spec = _spec(topology="chain", relays=2, remote_host="steem-2", remote_roles=["colony0", "relay1"])

    assert spec.roles_on("local") == ["witness", "observer", "relay2"]
    assert spec.roles_on("remote") == ["colony0", "relay1"]
    assert _spec().roles_on("local") == ["witness", "observer", "colony0"]
    assert _spec().roles_on("remote") == []


def test_clock_offset_comes_from_the_probe_with_the_shortest_round_trip() -> None:
    # the remote clock is 2 ms ahead; the slow probes' replies were delayed on the way back, which would bias them
    probes = [(10.0, 10.0035, 10.004), (20.0, 20.0021, 20.0002), (30.0, 30.0025, 30.003)]

    clock = remote.clock_offset(probes)

    assert clock["offset_s"] == pytest.approx(0.002)
    assert clock["uncertainty_s"] == pytest.approx(0.0001)
    assert clock["min_rtt_s"] == pytest.approx(0.0002)
    assert clock["median_rtt_s"] == pytest.approx(0.003)
    assert clock["probes"] == 3


def test_two_host_ports_come_from_below_the_ephemeral_range(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    port_range = tmp_path / "ip_local_port_range"
    port_range.write_text("32768\t60999\n")
    monkeypatch.setattr(harness, "_EPHEMERAL_PORTS", port_range)
    with contextlib.ExitStack() as stack:
        busy = stack.enter_context(socket.socket())
        busy.bind(("0.0.0.0", harness.free_ports(1)[0]))
        busy.listen()
        busy_port = busy.getsockname()[1]
        monkeypatch.setattr(harness, "_P2P_PORT_BASE", busy_port)

        ports = harness.free_ports(3)

    assert len(set(ports)) == 3
    assert all(busy_port < port < 32768 for port in ports)


_TIMESYNC_STATUS = """       Server: 192.168.3.1 (192.168.3.1)
Poll interval: 34min 8s (min: 32s; max 34min 8s)
      Stratum: 3
Root distance: 41.022ms (max: 5s)
       Offset: -94us
        Delay: 264us
"""


@pytest.mark.parametrize(
    ("text", "source", "ahead"),
    [
        (
            "Reference ID    : 25E7CA68 (ntp-nts-3.ps6.canonical.com)\nSystem time     : 0.000852 seconds slow of NTP time\n",
            "chrony",
            -0.000852,
        ),
        (
            "Reference ID    : 5BBD5B70 (ntp)\nSystem time     : 0.000684133 seconds fast of NTP time\n",
            "chrony",
            0.000684133,
        ),
        # timesyncd's offset is the server's clock minus this one's: -94 us means this clock is 94 us ahead
        ("sh: chronyc: not found\n" + _TIMESYNC_STATUS, "timesyncd", 0.000094),
        ("506 Cannot talk to daemon\nSystem has not been booted with systemd\n", None, None),
    ],
    # test-tools names a directory after each test and its parameters: the status texts would make it too long
    ids=["chrony-slow", "chrony-fast", "timesyncd", "none"],
)
def test_ntp_status_tells_how_far_the_clock_is_from_ntp_time(
    text: str, source: str | None, ahead: float | None
) -> None:
    status = remote.ntp_status(text)

    assert status["source"] == source
    assert status["ahead_of_ntp_s"] == (None if ahead is None else pytest.approx(ahead))
    assert (status["reference"] is None) is (ahead is None)


def _make_two_host_run(directory: Path, offset_s: float) -> Path:
    """_make_run with colony0 on a remote host whose clock is `offset_s` ahead: its timestamps carry that offset."""
    run_dir = _make_run(directory, "sample")
    remote_generated = run_dir / "remote" / "generated"
    remote_generated.mkdir(parents=True)
    shutil.move(run_dir / "generated" / "ApiNode1", remote_generated / "ApiNode1")
    colony_log = remote_generated / "ApiNode1" / "logs" / "p2p" / "p2p.log"
    shift_us = round(offset_s * 1e6)
    colony_log.write_text("".join(_relay_line("sample", "BRD", i, 1_000_000 + shift_us + i * 1000) for i in range(25)))
    meta = json.loads((run_dir / "out.json").read_text())
    colony_ticks = [{"7": ["colony", 0]}, {"7": ["colony", 1500]}]
    remote_out = {
        **meta,
        "roles": {"colony0": "ApiNode1"},
        "p2p_parameters": {"given": {}, "applied": {"colony0": {}}, "unsupported": {}},
        "p2p_loggers": {"colony0": list(p2p_loggers.LOGGERS)},
        "samples": [
            {"t": 2000.0 + 30 * i, "head": 115 + 10 * i, "ticks": {"colony0": colony_ticks[i]}} for i in (0, 1)
        ],
        "seed_links_s": 0.0,
        "container_host": "steem-2",
        "pids": {"colony0": 7},
        "links": [],
    }
    meta.update(
        roles={role: name for role, name in meta["roles"].items() if role != "colony0"},
        p2p_parameters={"given": {}, "applied": {}, "unsupported": {}},
        seed_links_s=1.5,
        pids={},
        links=[],
        container_host="steem-4",
        remote_host="steem-2",
        remote_roles=["colony0"],
    )
    clock = {
        "offset_s": offset_s,
        "uncertainty_s": 0.0001,
        "min_rtt_s": 0.0002,
        "median_rtt_s": 0.0003,
        "probes": 50,
        "ntp_offset_s": 0.0015,
    }
    (run_dir / "out.json").write_text(json.dumps(remote.merge_remote_part(meta, remote_out, clock)))
    return run_dir


def test_each_host_of_a_two_host_run_gets_its_own_load(tmp_path: Path) -> None:
    run_dir = _make_two_host_run(tmp_path / "chain-a-1", offset_s=0.005)
    meta = json.loads((run_dir / "out.json").read_text())
    samples = {
        part: [
            {"t": 1000.0 + 30 * i, "head": 105 + 10 * i, "ticks": {}, "host_busy": busy, "own": own, "part": part}
            for i, (busy, own) in enumerate(zip(host_busy, _OWN, strict=True))
        ]
        for part, host_busy in (("local", _QUIET_HOST), ("remote", _BUSY_HOST))
    }
    _edit_meta(
        run_dir, samples=[*samples["local"], *samples["remote"]], nproc=48, remote={**meta["remote"], "nproc": 32}
    )

    summary = report.summarize(Run.load(run_dir))

    assert summary["host_load"]["other_busy_cores"] == pytest.approx(1.0)
    assert summary["host_load"]["nproc"] == 48
    assert summary["remote_host_load"]["other_busy_cores"] == pytest.approx(5.0)
    assert summary["remote_host_load"]["nproc"] == 32
    text = report.format_summary(summary)
    assert "   host: 1.0 cores busy outside the run" in text
    assert "   remote host: 5.0 cores busy outside the run" in text
    assert "BUSY REMOTE HOST: 5.0 cores busy outside the run" in text
    assert "BUSY HOST" not in text
    rows = {line[:40].strip(): line[40:].split() for line in report.format_comparison([summary]).splitlines()}
    assert rows["busy host runs"][0] == "1.0"
    assert rows["remote cores busy outside the run"][0] == "5.0"


def test_a_two_host_run_reports_relay_latency_on_one_clock(tmp_path: Path) -> None:
    summary = report.summarize(Run.load(_make_two_host_run(tmp_path / "chain-a-1", offset_s=0.005)))

    # colony0's timestamps are 5 ms ahead; corrected, sampled transactions reach relay1 51 ms after it broadcast them
    assert summary["relay"]["relay1"]["median_ms"] == pytest.approx(51)
    assert summary["relay"]["witness"]["median_ms"] == pytest.approx(80)
    assert summary["relay_coverage"] == {"nodes": 3, "sampled": 25, "on_every_node": 25}
    assert summary["thread_cpu"]["colony0"]["TOTAL"] == pytest.approx(50)
    assert summary["thread_cpu"]["witness"]["TOTAL"] == pytest.approx(30)
    placement = summary["placement"]
    assert placement["local"] == {"host": "steem-x", "roles": ["witness", "observer", "relay1"]}
    assert placement["remote"] == {"host": "steem-2", "roles": ["colony0"]}
    assert placement["clock"]["offset_s"] == pytest.approx(0.005)
    assert "two hosts: steem-x (witness,observer,relay1) and steem-2 (colony0); remote clock +5.000 ms" in (
        report.format_summary(summary)
    )
    assert report.summarize(Run.load(_make_run(tmp_path / "single")))["placement"] is None


# Stand-ins for the driver container, one per host: each writes its nodes' logs, says it is ready, waits for the
# start signal and (the remote one) for the local part's end, then writes its out.json.
_FAKE_DRIVER = """
import json, os, signal, sys, time
from pathlib import Path
out_dir, tmp_dir, part, roles = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4:]
if os.environ.get("P2P_LOAD_TEST_FAILING_PART") == part:
    sys.exit(3)
for role in roles:
    (tmp_dir / "generated" / f"node-{role}").mkdir(parents=True)
    (tmp_dir / "generated" / f"node-{role}" / "stderr_0.log").write_text(part)
(out_dir / f"{part}.ready").write_text("{}")
while not (out_dir / f"{part}.go").is_file():
    time.sleep(0.02)
start = json.loads((out_dir / f"{part}.go").read_text())["t0"]
after_go = os.environ.get(f"P2P_LOAD_TEST_{part.upper()}_AFTER_GO")
if after_go == "fail":
    sys.exit(3)
if after_go in {"hang", "orphan"}:  # stuck, as a driver starting its nodes was: it misses the end of the run
    (tmp_dir / "driver.pid").write_text(str(os.getpid()))
    if after_go == "orphan":  # and the part that started it is gone
        os.kill(os.getppid(), signal.SIGKILL)
    while True:
        time.sleep(1)
while part == "remote" and not (out_dir / "remote.stop").is_file():
    time.sleep(0.02)
out = {
    "start": start, "roles": {role: f"node-{role}" for role in roles},
    "p2p_parameters": {"given": {}, "applied": {role: {} for role in roles}, "unsupported": {}},
    "p2p_loggers": {role: [] for role in roles}, "samples": [{"t": start, "head": 1, "ticks": {}}],
    "seed_links_s": 1.0 if part == "local" else 2.0, "container_host": part, "pids": {}, "links": [],
    "first": 1, "last": 2,
}
(out_dir / "out.json").write_text(json.dumps(out))
"""


def _fake_start_driver(
    spec: RunSpec, image: str, tmp_dir: Path, tools: dict[str, Path], part: str
) -> subprocess.Popen[bytes]:
    return subprocess.Popen([
        sys.executable,
        "-c",
        _FAKE_DRIVER,
        spec.out_dir,
        str(tmp_dir),
        part,
        *spec.roles_on(part),
    ])


def _fake_end_driver(spec: RunSpec, driver: subprocess.Popen[bytes]) -> None:
    if driver.poll() is None:
        driver.kill()
        driver.wait()


def _fake_driver_pids(tmp_root: Path) -> dict[str, int]:
    """The fake drivers stuck in a run, by run name, which stand for the run's containers."""
    return {path.parent.name: int(path.read_text()) for path in tmp_root.glob("*/driver.pid")}


def _fake_running_containers(tmp_root: Path) -> list[str]:
    alive = [name for name, pid in _fake_driver_pids(tmp_root).items() if _is_running(pid)]
    return [CONTAINER_PREFIX + name for name in alive]


def _fake_remove_container(tmp_root: Path, container: str) -> None:
    os.kill(_fake_driver_pids(tmp_root)[container.removeprefix(CONTAINER_PREFIX)], signal.SIGKILL)


def _is_running(pid: int) -> bool:
    stat = Path(f"/proc/{pid}/stat")
    # a killed orphan stays a zombie until whoever adopted it reaps it
    return stat.is_file() and stat.read_text().rpartition(")")[2].split()[0] not in {"Z", "X"}


# the remote host's `p2p-load` (part, clean-part), with the fake driver and its own tmpfs root
_REMOTE_COMMAND = """
import sys
from functools import partial
from pathlib import Path
from python.functional.p2p_load import __main__ as cli, harness
from python.functional.p2p_load import test_p2p_load_harness as t
harness.TMPFS_ROOT = Path(sys.argv[1])
harness._start_driver, harness._end_driver = t._fake_start_driver, t._fake_end_driver
harness.running_container_names = partial(t._fake_running_containers, harness.TMPFS_ROOT)
harness._remove_container = partial(t._fake_remove_container, harness.TMPFS_ROOT)
harness._STOPPED_PART_GRACE_S, harness._LEFTOVER_TMPFS_WAIT_S = 1, 0.2
sys.exit(cli.main(sys.argv[2:]))
"""


class _OtherHost(remote.RemoteHost):
    """A RemoteHost whose part runs here as a process, with its own run and tmpfs directories, 250 ms ahead."""

    def __init__(self, root: Path) -> None:
        super().__init__("steem-2")
        self._root = root

    def measure_clock(self) -> dict[str, Any]:
        return {"host": self.host, "offset_s": 0.25, "uncertainty_s": 0.0001}

    def start_part(self, request: dict[str, Any], log: Path) -> remote.RemotePart:
        out_dir = self._root / "runs" / request["spec"]["name"]
        request = {**request, "spec": {**request["spec"], "out_dir": str(out_dir)}}
        command = [sys.executable, "-c", _REMOTE_COMMAND, str(self._root / "shm"), "part"]
        return remote.RemotePart(command, request, log)

    def clean_part(self, name: str) -> list[str]:
        command = [sys.executable, "-c", _REMOTE_COMMAND, str(self._root / "shm"), "clean-part", name]
        return subprocess.run(command, capture_output=True, text=True, check=True).stdout.splitlines()

    def fetch(self, remote_dir: Path, local_dir: Path) -> None:
        shutil.copytree(self._root / "runs" / remote_dir.name, local_dir)


@pytest.fixture
def two_hosts(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> tuple[RunSpec, _OtherHost]:
    monkeypatch.setenv("PYTHONPATH", os.pathsep.join(sys.path))  # the remote part imports what this test does
    monkeypatch.setattr(harness, "TMPFS_ROOT", tmp_path / "shm")
    monkeypatch.setattr(harness, "_START_LEAD_S", 0.1)
    monkeypatch.setattr(harness, "_start_driver", _fake_start_driver)
    monkeypatch.setattr(harness, "_end_driver", _fake_end_driver)
    spec = _spec(
        name="split-1",
        out_dir=str(tmp_path / "runs" / "split-1"),
        colonies=2,
        remote_host="steem-2",
        remote_roles=["colony0", "colony1"],
        endpoints={"witness": "10.0.0.4:2001", "colony0": "10.0.0.2:2002", "colony1": "10.0.0.2:2003"},
    )
    return spec, _OtherHost(tmp_path / "steem-2")


def test_a_two_host_run_starts_both_hosts_together_and_keeps_both_hosts_logs(
    tmp_path: Path, two_hosts: tuple[RunSpec, _OtherHost]
) -> None:
    spec, other_host = two_hosts

    exit_code = harness.execute_run(spec, tmp_path / "runs", "image", {}, remote=other_host)

    assert exit_code == 0
    run_dir = Path(spec.out_dir)
    local_start = json.loads((run_dir / "local.go").read_text())["t0"]
    remote_start = json.loads((run_dir / "remote" / "remote.go").read_text())["t0"]
    assert remote_start - local_start == pytest.approx(0.25)  # one moment, on each host's own clock
    assert (run_dir / "remote" / "remote.stop").is_file()  # the remote part ran until the local one ended
    assert (run_dir / "generated" / "node-witness" / "stderr_0.log").read_text() == "local"
    assert (run_dir / "remote" / "generated" / "node-colony1" / "stderr_0.log").read_text() == "remote"
    out = json.loads((run_dir / "out.json").read_text())
    assert out["roles"] == {
        "witness": "node-witness",
        "observer": "node-observer",
        "colony0": "node-colony0",
        "colony1": "node-colony1",
    }
    assert out["clock"]["offset_s"] == pytest.approx(0.25)
    assert out["seed_links_s"] == pytest.approx(2.0)
    assert out["remote"]["container_host"] == "remote"
    assert [sample.get("part") for sample in out["samples"]] == [None, "remote"]
    assert not any((tmp_path / "shm").iterdir())
    assert not any((tmp_path / "steem-2" / "shm").iterdir())


def test_a_remote_part_failing_before_the_start_fails_the_run(
    tmp_path: Path, two_hosts: tuple[RunSpec, _OtherHost], monkeypatch: pytest.MonkeyPatch
) -> None:
    spec, other_host = two_hosts
    monkeypatch.setenv("P2P_LOAD_TEST_FAILING_PART", "remote")

    exit_code = harness.execute_run(spec, tmp_path / "runs", "image", {}, remote=other_host)

    assert exit_code == 3
    run_dir = Path(spec.out_dir)
    assert not (run_dir / "local.go").exists()  # neither host's nodes were started
    assert not (run_dir / "out.json").exists()
    assert "end split-1 exit=3" in (tmp_path / "runs" / "series.log").read_text()


def test_a_local_part_failing_ends_a_hung_remote_part_and_releases_its_tmpfs(
    tmp_path: Path,
    two_hosts: tuple[RunSpec, _OtherHost],
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    spec, other_host = two_hosts
    monkeypatch.setenv("P2P_LOAD_TEST_REMOTE_AFTER_GO", "hang")
    monkeypatch.setenv("P2P_LOAD_TEST_LOCAL_AFTER_GO", "fail")

    exit_code = harness.execute_run(spec, tmp_path / "runs", "image", {}, remote=other_host)

    assert exit_code == 3
    assert "the local part failed (exit 3); ending the remote part" in capsys.readouterr().err
    assert not (Path(spec.out_dir) / "remote" / "remote.stop").exists()  # it was not told to end on its own
    assert not any((tmp_path / "shm").iterdir())
    assert not any((tmp_path / "steem-2" / "shm").iterdir())
    assert _fake_running_containers(tmp_path / "steem-2" / "shm") == []
    assert "end split-1 part=remote" in (tmp_path / "steem-2" / "runs" / "series.log").read_text()


def test_what_a_remote_part_that_died_left_behind_is_removed_and_reported(
    tmp_path: Path,
    two_hosts: tuple[RunSpec, _OtherHost],
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    spec, other_host = two_hosts
    monkeypatch.setenv("P2P_LOAD_TEST_REMOTE_AFTER_GO", "orphan")
    remote_shm = tmp_path / "steem-2" / "shm"

    exit_code = harness.execute_run(spec, tmp_path / "runs", "image", {}, remote=other_host)

    assert exit_code == -signal.SIGKILL
    left = f"left container {CONTAINER_PREFIX}split-1, tmpfs {remote_shm / 'split-1'}; removed"
    assert left in capsys.readouterr().err
    assert left in (tmp_path / "runs" / "series.log").read_text()
    assert not any(remote_shm.iterdir())
    assert not any((tmp_path / "shm").iterdir())
    assert _fake_running_containers(remote_shm) == []


def test_a_remote_driver_that_misses_the_end_is_ended_after_a_while(
    tmp_path: Path, two_hosts: tuple[RunSpec, _OtherHost], monkeypatch: pytest.MonkeyPatch
) -> None:
    spec, other_host = two_hosts
    monkeypatch.setenv("P2P_LOAD_TEST_REMOTE_AFTER_GO", "hang")

    exit_code = harness.execute_run(spec, tmp_path / "runs", "image", {}, remote=other_host)

    assert exit_code != 0
    assert (Path(spec.out_dir) / "remote" / "remote.stop").is_file()
    assert not any((tmp_path / "steem-2" / "shm").iterdir())
    assert _fake_running_containers(tmp_path / "steem-2" / "shm") == []
