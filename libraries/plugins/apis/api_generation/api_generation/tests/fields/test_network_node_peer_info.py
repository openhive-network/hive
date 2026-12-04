# private-test-exempt: tests NetworkNodeGetConnectedPeersResponse from hiveio_api._validation.network_node_api and UnexpectedFieldWarning from hiveio_api._base in the same file; both private modules are needed here and no single mirror covers both
"""Responses of `network_node_api.get_connected_peers` - peer details are a free-form object growing with hived."""

from __future__ import annotations

import warnings

import pytest
from hiveio_api._base import UnexpectedFieldWarning
from hiveio_api._validation.network_node_api import NetworkNodeGetConnectedPeersResponse
from hiveio_api.network_node_api.network_node_api_description import (
    NetworkNodeGetConnectedPeersResponse as PublicNetworkNodeGetConnectedPeersResponse,
)
from hiveio_api.validation import validate


def peer_info(**overrides: object) -> dict[str, object]:
    """Peer details with every key `node_impl::get_connected_peers` puts in them (libraries/net/node.cpp)."""
    return {
        "addr": "198.51.100.17:2001",
        "addrlocal": "192.0.2.5:47312",
        "services": "00000001",
        "lastsend": 1759834562,
        "lastrecv": 1759834563,
        "bytessent": 1834221,
        "bytesrecv": 95736112,
        "conntime": "2025-10-07T10:12:44",
        "pingtime": "",
        "pingwait": "",
        "version": "",
        "subver": "Hive Node",
        "inbound": False,
        "firewall_status": "unknown",
        "startingheight": "",
        "banscore": "",
        "syncnode": "",
        "fc_git_revision_sha": "4fbad2cd2b4f0d3c6c2e5f2a7f3a1e9b2b8c4d11 (same as ours)",
        "fc_git_revision_unix_timestamp": "2025-09-30T14:21:07",
        "fc_git_revision_age": "7 days ago (same as ours)",
        "platform": "linux",
        "user_agent": "Hive Node",
        "core_protocol_version": 106,
        "current_head_block": "05f5e3a1c2d9b5e8a6b0f1d3e4c5b6a798877665",
        "current_head_block_number": 99999649,
        "current_head_block_time": "2025-10-07T10:56:03",
        "last_useful_data_time": "2025-10-07T10:56:03",
        "last_item_exchange_time": "2025-10-07T10:56:02",
        "withholding_strikes": 2,
        "block_fetching_deprioritized": True,
        "block_delivery_ms": 412,
        "transaction_replies_backlogged": False,
        "transaction_replies_refused": 7,
        "transaction_fetching_demoted": True,
        **overrides,
    }


def connected_peers(info: dict[str, object]) -> dict[str, object]:
    return {"connected_peers": [{"version": 0, "host": "198.51.100.17:2001", "info": info}]}


def without_block_delivery_time() -> dict[str, object]:
    info = peer_info()
    del info["block_delivery_ms"]  # emitted only when the delivery time of the peer is known
    return info


@pytest.mark.parametrize(
    "info", [peer_info(), without_block_delivery_time()], ids=["delivery_time", "no_delivery_time"]
)
def test_response_with_all_keys_of_peer_details_is_decoded(info: dict[str, object]) -> None:
    # ACT
    response = NetworkNodeGetConnectedPeersResponse.parse_builtins(connected_peers(info))

    # ASSERT
    decoded = response.connected_peers[0].info
    assert decoded.withholding_strikes == 2
    assert decoded.block_fetching_deprioritized is True
    assert decoded.transaction_replies_refused == 7
    assert decoded.transaction_fetching_demoted is True
    assert validate(connected_peers(info), NetworkNodeGetConnectedPeersResponse) == []


def test_peer_details_accept_keys_they_do_not_list() -> None:
    # ARRANGE
    data = connected_peers(peer_info(made_up_key=1))

    # ACT
    response = NetworkNodeGetConnectedPeersResponse.parse_builtins(data)

    # ASSERT
    assert response.connected_peers[0].info.block_delivery_ms == 412
    assert validate(data, NetworkNodeGetConnectedPeersResponse) == []


def test_listed_keys_of_peer_details_are_still_validated() -> None:
    # ACT
    errors = validate(connected_peers(peer_info(withholding_strikes="many")), NetworkNodeGetConnectedPeersResponse)

    # ASSERT
    assert [error.path for error in errors] == ["$.connected_peers[0].info.withholding_strikes"], errors


def test_public_model_declares_all_keys_of_peer_details() -> None:
    # ACT
    with warnings.catch_warnings():
        warnings.simplefilter("error", UnexpectedFieldWarning)
        response = PublicNetworkNodeGetConnectedPeersResponse.from_builtins(connected_peers(peer_info()))

    # ASSERT
    assert response.connected_peers[0].info.transaction_replies_backlogged is False
    assert response.connected_peers[0].info.withholding_strikes == 2
