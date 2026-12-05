from __future__ import annotations

from typing import TYPE_CHECKING

import pytest

from test_tools import complex_networks as ttcn
from test_tools.exceptions import FailedToStartExecutableError

if TYPE_CHECKING:
    from pathlib import Path

# test-tools starts an offset node's clock this many seconds before `head block time - offset`
# (see `get_relative_time_offset_from_timestamp`), while hived refuses to start when its head block
# is more than `allow_future_time` (also 5 s) ahead of its clock. Offsets are shifted by this lead so
# a node's clock starts exactly at `head block time - offset`, whatever its startup takes.
_TEST_TOOLS_TIME_OFFSET_LEAD = 5
# hived logs the reason for an early exit before its ~55-line shutdown sequence
_STDERR_TAIL_LINES = 80


class _BuilderCapture:
    def __init__(self) -> None:
        self.builder: ttcn.NetworksBuilder | None = None

    def prepare(self, builder: ttcn.NetworksBuilder) -> None:
        self.builder = builder


def _stderr_tail(stderr: Path) -> str:
    if not stderr.exists():
        return "<no stderr.log>"
    return "\n".join(stderr.read_text(errors="replace").splitlines()[-_STDERR_TAIL_LINES:])


def _prepare_network_with_time_offsets(
    architecture: ttcn.NetworksArchitecture, block_log_directory_name: Path
) -> ttcn.NetworksBuilder:
    time_offsets = [
        offset - _TEST_TOOLS_TIME_OFFSET_LEAD for offset in ttcn.prepare_time_offsets(architecture.nodes_number)
    ]
    capture = _BuilderCapture()
    try:
        return ttcn.run_whole_network(architecture, block_log_directory_name, time_offsets, capture)
    except FailedToStartExecutableError as error:
        nodes = capture.builder.nodes if capture.builder is not None else []
        tails = "\n".join(
            f"--- {node} stderr.log tail:\n{_stderr_tail(node.directory / 'stderr.log')}"
            for node in nodes
            if not node.is_running()
        )
        raise FailedToStartExecutableError(f"A node with a time offset failed to start\n{tails}") from error


@pytest.fixture()
def prepare_with_many_witnesses() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "FullApiNode": True, "WitnessNodes": [3, 3, 2, 2]},
            {"FullApiNode": True, "WitnessNodes": [3, 3, 2, 2]},
        ]
    }
    architecture = ttcn.NetworksArchitecture()
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_10_10"))


@pytest.fixture()
def prepare_fork_2_sub_networks_00() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "FullApiNode": True, "WitnessNodes": [3]},
            {"FullApiNode": True, "WitnessNodes": [18]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_2_sub_networks_00"))


@pytest.fixture()
def prepare_fork_2_sub_networks_01() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "FullApiNode": True, "WitnessNodes": [6]},
            {"FullApiNode": True, "WitnessNodes": [17]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_2_sub_networks_01"))


@pytest.fixture()
def prepare_fork_2_sub_networks_02() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "FullApiNode": True, "WitnessNodes": [6]},
            {"FullApiNode": True, "WitnessNodes": [17]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_2_sub_networks_02"))


@pytest.fixture()
def prepare_fork_2_sub_networks_03() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "FullApiNode": True, "WitnessNodes": [3]},
            {"FullApiNode": True, "WitnessNodes": [18]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_2_sub_networks_03"))


@pytest.fixture()
def prepare_obi_throw_exception_00() -> ttcn.NetworksBuilder:
    config = {
        "networks": [{"InitNode": True, "ApiNode": True, "WitnessNodes": [10]}, {"ApiNode": True, "WitnessNodes": [11]}]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_obi_throw_exception_00"))


@pytest.fixture()
def prepare_obi_throw_exception_01() -> ttcn.NetworksBuilder:
    config = {
        "networks": [{"InitNode": True, "ApiNode": True, "WitnessNodes": [10]}, {"ApiNode": True, "WitnessNodes": [11]}]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_obi_throw_exception_01"))


@pytest.fixture()
def prepare_obi_throw_exception_02() -> ttcn.NetworksBuilder:
    config = {
        "networks": [{"InitNode": True, "ApiNode": True, "WitnessNodes": [10]}, {"ApiNode": True, "WitnessNodes": [11]}]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_obi_throw_exception_02"))


@pytest.fixture()
def prepare_fork_3_sub_networks_00() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "ApiNode": True, "WitnessNodes": [3]},
            {"ApiNode": True, "WitnessNodes": [4]},
            {"ApiNode": True, "WitnessNodes": [14]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_3_sub_networks_00"))


@pytest.fixture()
def prepare_fork_3_sub_networks_01() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "ApiNode": True, "WitnessNodes": [7]},
            {"ApiNode": True, "WitnessNodes": [7]},
            {"ApiNode": True, "WitnessNodes": [7]},
        ]
    }
    architecture = ttcn.NetworksArchitecture(True)
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_fork_3_sub_networks_01"))


@pytest.fixture()
def prepare_17_3() -> ttcn.NetworksBuilder:
    config = {
        "networks": [{"InitNode": True, "ApiNode": True, "WitnessNodes": [17]}, {"ApiNode": True, "WitnessNodes": [3]}]
    }
    architecture = ttcn.NetworksArchitecture()
    architecture.load(config)
    return ttcn.prepare_network(architecture, ttcn.create_block_log_directory_name("block_log_17_3"))


@pytest.fixture()
def prepare_4_4_4_4_4() -> ttcn.NetworksBuilder:
    config = {
        "networks": [
            {"InitNode": True, "WitnessNodes": [4]},
            {"ApiNode": True, "WitnessNodes": [4]},
            {"WitnessNodes": [4]},
            {"WitnessNodes": [4]},
            {"WitnessNodes": [4]},
        ]
    }
    architecture = ttcn.NetworksArchitecture()
    architecture.load(config)
    return _prepare_network_with_time_offsets(architecture, ttcn.create_block_log_directory_name("block_log_4_4_4_4_4"))
