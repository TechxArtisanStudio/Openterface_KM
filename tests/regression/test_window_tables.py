"""Layer 0 — the pricing tables and the formula, with no hardware.

`docs/ble-eth-receive-window.md` is the maintained lookup table for the receive
window: every (free chunks, segment size) pair the bench has produced. The
firmware's `win_for_free_chunks()` and this suite's `window_for_free_chunks()`
are two more copies of the same arithmetic. Three copies drift; this test makes
the drift visible at the cheapest possible moment — a table row is edited, or
the formula changes, and CI says which row no longer holds.

It runs with no board, no ssh and no network, so it is the one part of the
suite that belongs in CI (see `.github/workflows/build.yml`).
"""
from __future__ import annotations

import pathlib
import re

import pytest

from benchkit import (
    DATA_SLOTS,
    TCP_MSS,
    seg_cost,
    window_for_free_chunks,
)

DOC = pathlib.Path(__file__).resolve().parents[2] / "docs" / "ble-eth-receive-window.md"

pytestmark = [pytest.mark.formula]

# Table letter -> the segment size its rows are priced at. The heading is
# checked against this map, so renaming a table cannot silently re-price it.
TABLES = {
    "A": (1460, "peer MSS 1 460"),
    "B": (536, "peer MSS 536"),
    "C": (512, "512 B"),
}

_ROW = re.compile(r"^\|\s*(\d+)\s*\|\s*([\d\s\u2009\u00a0]+?)\s*\|")
_SECTION = re.compile(r"^##\s+(\d+\.\s*Table\s+([ABC])\b.*)$", re.M)


def _number(text: str) -> int:
    """'2 920' (thin space, nbsp or plain) -> 2920."""
    return int(re.sub(r"[^\d]", "", text))


def _tables() -> dict[str, list[tuple[int, int]]]:
    """{table letter: [(free chunks, window), ...]} read from the document.

    A table's rows stop at the next level-2 heading of *any* kind: §7 onwards
    has its own tables whose first column is also a byte count, and a naive
    "next Table heading" scan would swallow them (a row reading `1 460 | 7`).
    """
    text = DOC.read_text(encoding="utf-8")
    sections = list(_SECTION.finditer(text))
    assert sections, f"no `## n. Table A/B/C` sections in {DOC}"

    borders = [m.start() for m in re.finditer(r"^##\s+", text, re.M)]
    out: dict[str, list[tuple[int, int]]] = {}
    for match in sections:
        letter, title = match.group(2), match.group(1)
        mss, expected_title = TABLES[letter]
        assert expected_title.replace(" ", "") in title.replace(" ", ""), (
            f"Table {letter} is headed {title.strip()!r} but the suite prices it "
            f"at {mss} B; update TABLES in {pathlib.Path(__file__).name}"
        )

        end = next((b for b in borders if b >= match.end()), len(text))
        rows = []
        for line in text[match.end():end].splitlines():
            found = _ROW.match(line)
            if found:
                rows.append((int(found.group(1)), _number(found.group(2))))
        assert rows, f"Table {letter} has no data rows"
        out[letter] = rows
    return out


@pytest.fixture(scope="module")
def tables():
    return _tables()


@pytest.mark.parametrize("letter", sorted(TABLES))
def test_every_free_chunk_count_is_listed(tables, letter):
    """Every table lists all 15 free-chunk counts, 14 down to 0."""
    assert [free for free, _ in tables[letter]] == list(range(DATA_SLOTS, -1, -1))


@pytest.mark.parametrize("letter", sorted(TABLES))
def test_table_matches_the_formula(tables, letter):
    """Each documented window re-derives from `win_for_free_chunks()`."""
    mss = TABLES[letter][0]
    for free, documented in tables[letter]:
        assert window_for_free_chunks(free, mss) == documented, (
            f"Table {letter} (MSS {mss}) row {free}: documents {documented} B, "
            f"formula gives {window_for_free_chunks(free, mss)} B"
        )


@pytest.mark.parametrize("letter", sorted(TABLES))
def test_table_never_over_commits(tables, letter):
    """Every documented window fits the data path's slots.

    The `worst case queued` column says the same thing as `free chunks`, and
    that equality *is* the promise: a window priced at N chunks may never cost
    more than N fragments when the peer sends full segments.
    """
    mss = TABLES[letter][0]
    for free, documented in tables[letter]:
        cost = seg_cost(documented, mss)
        assert cost <= DATA_SLOTS, (
            f"Table {letter} row {free}: {documented} B costs {cost} fragments, "
            f"only {DATA_SLOTS} slots exist"
        )
        assert cost == free, (
            f"Table {letter} row {free}: {documented} B costs {cost} fragments; "
            f"the promise is that it costs exactly {free}"
        )


def test_peak_window_is_two_segments_only_at_a_1460_peer(tables):
    """`win_max` is 14 chunks, which is "two segments" only when 7 divide 14.

    At MSS 1 460 (`frags_per_seg` 7) the peak lands exactly on 2 x MSS = 2 920 B,
    which is why "two segments" is the shorthand in the docs. At 536 the same
    14 chunks buy 4 full segments plus 2 fragments (2 614 B), and at 512 B
    segments 2 518 B — a flat "2 x MSS" is exactly the assumption that was
    wrong before `0095ab7`.
    """
    for letter, (mss, _) in TABLES.items():
        peak = window_for_free_chunks(DATA_SLOTS, mss)
        assert peak == tables[letter][0][1], f"Table {letter} top row: {peak}"
        if mss == TCP_MSS:
            assert peak == 2 * mss
        else:
            assert peak != 2 * mss


def test_the_old_flat_formula_would_over_commit():
    """The 1 460-priced window at a 536 peer is what these tables prevent.

    Kept as an executable record of the 2026-11-27 bug: 2 920 B of 536-byte
    segments costs 17 fragments against 14 slots, which is the intermittent
    `0x16 push_fail = 2` that `0095ab7` removed.
    """
    flat = window_for_free_chunks(DATA_SLOTS, TCP_MSS)
    assert seg_cost(flat, 536) > DATA_SLOTS
