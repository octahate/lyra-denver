"""Decode Denver button edges from the stock firmware's read-only input state."""

import struct

from denver_ram_hello_trial import read_mem
from payload import KEY


class Buttons:
    def __init__(self):
        self.actions = {35: 'volume-up', 34: 'volume-down'}
        self.previous = None
        self.last_action = {}

    def step(self, raw, signed, back, now):
        previous, self.previous = self.previous, (raw, signed, back)
        if previous is None:
            return None
        last_raw, last_signed, last_back = previous
        if back:
            if last_back:
                return None
            action, source = 'back', 'touch-special'
        elif raw in self.actions:
            action = self.actions[raw]
            if raw != last_raw:
                source = 'code-change'
            elif signed in (-1, 1) and last_signed not in (-1, 1):
                source = 'signed-edge'
            else:
                return None
        else:
            return None
        if now - self.last_action.get(action, float('-inf')) < .18:
            return None
        self.last_action[action] = now
        return action, source

    def sample(self, cam, special, now, journal):
        signed, raw = struct.unpack('<iI', read_mem(cam, KEY + 4, 8))
        back = special == 4
        if self.previous != (raw, signed, back):
            journal.record('button_sample', raw=raw, signed=signed, back_special=back)
        event = self.step(raw, signed, back, now)
        if event:
            action, source = event
            journal.record('button_detected', action=action, source=source, raw=raw, signed=signed)
            return action
        return None
