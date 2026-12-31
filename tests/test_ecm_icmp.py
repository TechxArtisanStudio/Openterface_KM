#!/usr/bin/env python3
"""Test ECM bridge connectivity using ICMP Echo and SSH.

Tests the ECM bridge data path by:
    1. Pinging the Target PC through the bridge
    2. Verifying SSH connectivity to the Target PC

The firmware operates as a pure Ethernet bridge — no diagnostic IP.

Target address and SSH user are configurable so the same suite works on any
host (the NCM bridge subnet is 192.168.20.x on current firmware, older
builds used 192.168.11.x):

    OPENTERFACE_TARGET      Target PC IP          (default 192.168.20.2)
    OPENTERFACE_SSH_USER    SSH login user        (default current user)

Requires:
    - Openterface USB device connected with ECM bridge active

Usage:
    .venv/bin/python -m pytest tests/test_ecm_icmp.py -v
    OPENTERFACE_TARGET=192.168.20.2 OPENTERFACE_SSH_USER=admin \
        .venv/bin/python -m pytest tests/test_ecm_icmp.py -v
"""

from __future__ import annotations

import getpass
import os
import subprocess

import pytest

# ---------------------------------------------------------------------------
# ECM bridge network configuration
# ---------------------------------------------------------------------------

TARGET_IP = os.environ.get("OPENTERFACE_TARGET", "192.168.20.2")
SSH_USER = os.environ.get("OPENTERFACE_SSH_USER", getpass.getuser())


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------

class TestECM_Bridge:
    """ECM bridge connectivity tests."""

    def test_target_ping_system_level(self):
        """Verify Target PC is reachable via standard system ping.

        This tests the ECM bridge forwarding path: Host → firmware → Target PC.
        """
        result = subprocess.run(
            ["ping", "-c", "3", "-W", "2", TARGET_IP],
            capture_output=True,
            text=True,
            timeout=15,
        )
        assert result.returncode == 0, (
            f"Ping to Target PC {TARGET_IP} failed:\n{result.stdout}\n{result.stderr}"
        )
        assert "0.0% packet loss" in result.stdout or "0% packet loss" in result.stdout

    def test_target_ssh_connectivity(self):
        """Verify SSH connectivity to Target PC through ECM bridge."""
        result = subprocess.run(
            [
                "ssh", "-o", "ConnectTimeout=5",
                "-o", "StrictHostKeyChecking=no",
                "-o", "BatchMode=yes",
                f"{SSH_USER}@{TARGET_IP}",
                "echo SSH_OK",
            ],
            capture_output=True,
            text=True,
            timeout=15,
        )
        # SSH_OK in stdout or password prompt (means TCP connected)
        connected = (
            "SSH_OK" in result.stdout
            or "password" in result.stderr.lower()
            or result.returncode == 0
        )
        assert connected, (
            f"SSH to {SSH_USER}@{TARGET_IP} failed:\n"
            f"stdout: {result.stdout}\nstderr: {result.stderr}"
        )
