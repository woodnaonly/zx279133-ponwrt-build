#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only ESP replay-state feasibility test using candidate SE primitives.

Models the published IOC_GLOCK and 64-bit IOC_STAT add/sub experiments,
not their SK-D840N timing, visibility, failure reporting or isolation.
"""

import random


U32 = (1 << 32) - 1
U64 = (1 << 64) - 1
WINDOW = 32
MARKER, TOP, BITMAP = range(3)


class LostCompletion(Exception):
    pass


class StatSlot:
    def __init__(self, fail_at=None, applied=False, settled=True):
        self.cells = [0, 0, 0]
        self.lock = False
        self.fail_at = fail_at
        self.applied = applied
        self.settled = settled
        self.writes = 0

    def update(self, cell, delta):
        if not self.lock or not 0 < abs(delta) <= U32:
            raise ValueError('expected held lock and 32-bit nonzero add/sub magnitude')
        self.writes += 1
        lost = self.writes == self.fail_at
        if not lost or self.applied:
            self.cells[cell] = (self.cells[cell] + delta) & U64
        if lost:
            raise LostCompletion

    def replace(self, cell, value):
        delta = value - self.cells[cell]
        if delta:
            self.update(cell, delta)

    def receive(self, sequence, authenticated):
        if not authenticated or not 0 < sequence <= U32 or self.lock:
            return False
        self.lock = True
        release = True
        try:
            marker, top, bitmap = self.cells
            if marker & 1 or top > U32 or bitmap > U32:
                return False
            distance = sequence - top
            if distance > 0:
                new_top = sequence
                new_bitmap = ((bitmap << distance) & U32 if distance < WINDOW else 0) | 1
            elif distance <= -WINDOW or bitmap & (1 << -distance):
                return False
            else:
                new_top = top
                new_bitmap = bitmap | (1 << -distance)
            self.update(MARKER, 1)
            self.replace(TOP, new_top)
            self.replace(BITMAP, new_bitmap)
            self.update(MARKER, 1)
            return True
        except LostCompletion:
            release = self.settled
            return False
        finally:
            if release:
                self.lock = False


def check():
    rng = random.Random(133)
    slot = StatSlot()
    top = 0
    seen = set()
    sequences = [0, 1, 3, 2, 2, 35, 4, 3]
    for _ in range(1000):
        sequences.append(max(1, max(sequences) + rng.randint(-64, 40)))
    sequences += [U32 - 2, U32, U32 - 1, U32, U32 + 1, 1]
    for seq in sequences:
        before = slot.cells[:]
        if slot.receive(seq, False) or slot.cells != before:
            raise ValueError('unauthenticated input changed replay state')
        expected = 0 < seq <= U32 and seq > top - WINDOW and seq not in seen
        if slot.receive(seq, True) != expected:
            raise ValueError(f'replay classification mismatch for {seq}')
        if expected:
            top = max(top, seq)
            seen.add(seq)
            seen = {s for s in seen if s > top - WINDOW}
        elif slot.cells != before:
            raise ValueError('rejected input changed replay state')
        bitmap = sum(1 << (top - s) for s in seen)
        if slot.cells[TOP:] != [top, bitmap] or slot.cells[MARKER] & 1:
            raise ValueError('replay state mismatch')

    for fail_at in range(1, 5):
        slot = StatSlot(fail_at, settled=False)
        if slot.receive(5, True) or not slot.lock or slot.receive(6, True):
            raise ValueError('uncertain late write did not quarantine the slot')
        for applied in (False, True):
            slot = StatSlot(fail_at, applied)
            if slot.receive(5, True):
                raise ValueError('packet approved despite lost completion')
            before = slot.cells[:]
            unchanged = fail_at == 1 and not applied
            committed = fail_at == 4 and applied
            if slot.receive(5, True) != unchanged:
                raise ValueError('uncertain replay candidate was not handled correctly')
            if not unchanged and slot.cells != before:
                raise ValueError('rejected retry changed replay state')
            if not unchanged and slot.receive(6, True) != committed:
                raise ValueError('dirty slot did not remain fail-closed')

    slot = StatSlot()
    slot.lock = True
    if slot.receive(1, True) or any(slot.cells):
        raise ValueError('busy slot accepted a packet')
    print(f'{len(sequences)} replay-window cases and 12 lost-completion cases passed')
    print('Candidate requires three isolated 64-bit counters and one serializing lock')


if __name__ == '__main__':
    check()
