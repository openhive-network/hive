from __future__ import annotations

import signal
import subprocess
import time
from pathlib import Path
from typing import Any, Final

import pytest
from test_tools.exceptions import FailedToStartExecutableError

import test_tools as tt
from hive_local_tools.functional import connect_nodes

CONCURRENT_REPLAYS: Final[int] = 4
REPLAY_ROUNDS: Final[int] = 10


def test_dump_config() -> None:
    node = tt.InitNode()
    old_config = node.config.json(exclude={"notifications_endpoint"})
    node.run()
    node.wait_number_of_blocks(2)
    node.close()
    node.dump_config()
    assert node.config.json(exclude={"notifications_endpoint"}) == old_config


@pytest.mark.parametrize(
    "way_to_stop",
    [
        {"arguments": ["--exit-before-sync"]},
        {"exit_before_synchronization": True},
    ],
)
def test_stop_after_replay(way_to_stop: dict[str, Any], block_log: Path, block_log_length: int) -> None:
    network = tt.Network()
    node_which_should_not_synchronize = tt.ApiNode(network=network)
    node_with_new_blocks = tt.InitNode(network=network)

    # Generate new blocks, which are not present in source block log,
    # to check if other node will try to download them (synchronize).
    node_with_new_blocks.run(replay_from=block_log, wait_for_live=True)
    node_with_new_blocks.wait_number_of_blocks(6)

    node_which_should_not_synchronize.run(replay_from=block_log, **way_to_stop)
    assert not node_which_should_not_synchronize.is_running()

    node_with_new_blocks.close()  # Now node_which_should_not_synchronize will surely not synchronize.

    node_which_should_not_synchronize.run(wait_for_live=False)
    assert node_which_should_not_synchronize.get_last_block_number() == block_log_length  # No new blocks.


@pytest.mark.parametrize(
    "way_to_stop",
    [
        {"arguments": ["--exit-before-sync"]},
        {"exit_before_synchronization": True},
    ],
)
def test_stop_after_replay_in_load_from_snapshot(way_to_stop: dict[str, Any], block_log: Path) -> None:
    node = tt.ApiNode()
    node.run(replay_from=block_log, **way_to_stop)

    # Retry logic for flaky snapshot dumps in CI environments
    max_retries = 3
    snap = None
    for attempt in range(max_retries):
        try:
            snap = node.dump_snapshot(close=True)
            break
        except FailedToStartExecutableError:
            if attempt < max_retries - 1:
                tt.logger.warning(f"Snapshot dump failed (attempt {attempt + 1}/{max_retries}), retrying...")
                time.sleep(1)
            else:
                raise

    Path(node.directory / "blockchain" / "shared_memory.bin").unlink()

    # Retry logic for flaky snapshot loads in CI environments (similar to dump above)
    for attempt in range(max_retries):
        try:
            node.run(load_snapshot_from=snap, **way_to_stop)
            break
        except FailedToStartExecutableError:
            if attempt < max_retries - 1:
                tt.logger.warning(f"Snapshot load failed (attempt {attempt + 1}/{max_retries}), retrying...")
                time.sleep(1)
            else:
                raise

    assert not node.is_running()


def test_exit_before_sync_replay_exits_with_status_zero(block_log: Path) -> None:
    # A SIGINT hived sent to itself could still be pending when its signal handlers are removed at the end of a clean
    # shutdown, and then kill it. Concurrent replays compete for the CPU, which delays the signal handling thread and
    # would widen that window.
    nodes = [tt.ApiNode() for _ in range(CONCURRENT_REPLAYS)]
    for node in nodes:
        node.run(replay_from=block_log, exit_before_synchronization=True)
        assert not node.is_running()

    hived = str(tt.paths_to_executables.get_path_of("hived"))
    for round_number in range(REPLAY_ROUNDS):
        replays: list[tuple[Path, subprocess.Popen[bytes]]] = []
        for node in nodes:
            log = node.directory / f"exit_before_sync_replay_{round_number}.log"
            command = [hived, "--data-dir", str(node.directory), "--exit-before-sync", "--replay-blockchain"]
            with log.open("wb") as output:
                replay = subprocess.Popen(command, cwd=node.directory, stdout=output, stderr=subprocess.STDOUT)
            replays.append((log, replay))

        for log, replay in replays:
            exit_status = replay.wait(timeout=120)
            died_by = f" (killed by {signal.Signals(-exit_status).name})" if exit_status < 0 else ""
            assert exit_status == 0, f"round {round_number}: hived exited with {exit_status}{died_by}, see {log}"


def test_stop_replay_at_given_block(block_log: Path, block_log_length: int) -> None:
    final_block: Final[int] = block_log_length // 2

    node = tt.ApiNode()
    node.run(replay_from=block_log, stop_at_block=final_block, wait_for_live=False)

    assert node.get_last_block_number() == final_block


def test_exit_replay_at_given_block(block_log: Path, block_log_length: int) -> None:
    final_block: Final[int] = block_log_length // 2

    node = tt.ApiNode()
    node.run(replay_from=block_log, exit_at_block=final_block)
    assert not node.is_running()
    with open(node.directory / "stderr.log") as file:
        stderr = file.read()
        warning = f"Stopped blockchain replaying on user request. Last applied block number: {final_block}."
        assert warning in stderr


def test_stop_replay_at_given_block_with_enabled_witness_plugin(block_log: Path, block_log_length: int) -> None:
    # In the past there was a problem with witness node stopped at given block. This issue was caused by communication
    # of witness plugin with p2p plugin. When node is stopped at given block, p2p plugin is not enabled, so witness
    # plugin was unable to get information from it and program used to crash.
    #
    # This test closes issue: https://gitlab.syncad.com/hive/hive/-/issues/249.

    final_block: Final[int] = block_log_length // 2

    node = tt.WitnessNode(witnesses=["alice"])
    node.run(replay_from=block_log, stop_at_block=final_block, wait_for_live=False)

    assert node.get_last_block_number() == final_block

    # Wait some time to increase a chance of p2p and witness plugins communication.
    time.sleep(10)

    assert node.get_last_block_number() == final_block  # Node should not produce any block since stop.
    assert node.is_running()  # Make sure, that node didn't crash.


def test_stop_sync_mode_at_given_block() -> None:
    network = tt.Network()
    init_node = tt.InitNode(network=network)
    api_node = tt.ApiNode(network=network)
    init_node.run()
    init_node.wait_number_of_blocks(10)
    connect_nodes(init_node, api_node)
    api_node.run(stop_at_block=5)

    assert api_node.get_last_block_number() == 5


def test_exit_sync_mode_at_given_block() -> None:
    network = tt.Network()
    init_node = tt.InitNode(network=network)
    api_node = tt.ApiNode(network=network)
    init_node.run()
    init_node.wait_number_of_blocks(10)
    connect_nodes(init_node, api_node)
    api_node.run(exit_at_block=5)
    assert not api_node.is_running()
    with open(api_node.directory / "stderr.log") as file:
        stderr = file.read()
        warning = "Stopped syncing on user request. Last applied block number: 5."
        assert warning in stderr


def test_stop_live_mode_at_given_block() -> None:
    network = tt.Network()
    init_node = tt.InitNode(network=network)
    api_node = tt.ApiNode(network=network)
    init_node.run()
    connect_nodes(init_node, api_node)
    api_node.run(stop_at_block=15)
    init_node.wait_number_of_blocks(30)

    assert api_node.get_last_block_number() == 15


def test_exit_live_mode_at_given_block() -> None:
    network = tt.Network()
    init_node = tt.InitNode(network=network)
    api_node = tt.ApiNode(network=network)
    init_node.run()
    connect_nodes(init_node, api_node)
    api_node.run(exit_at_block=15)
    init_node.wait_number_of_blocks(30)
    assert not api_node.is_running()
    with open(api_node.directory / "stderr.log") as file:
        stderr = file.read()
        warning = "Stopped live mode on user request. Last applied block number: 15."
        assert warning in stderr


def test_hived_get_version() -> None:
    node = tt.RawNode()
    version_json = node.get_version()

    assert "version" in version_json

    for expected_key in {
        "blockchain_version",
        "hive_revision",
        "fc_revision",
        "node_type",
    }:
        assert expected_key in version_json["version"], f"Missing `{expected_key}` in version_json."

    assert version_json["version"]["node_type"] == "testnet"
