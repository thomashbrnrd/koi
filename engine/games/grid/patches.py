"""GRID Autosport 1.0.0: two faults of the game's own movie code, that a console's timing hides.

WORDS {guest address: (old, new instruction)}: the nce build. PATCHES: the ir build (only the first fix so far).
"""

WORDS = {
    # 0x7000591850 allocates min(samples decoded, room left in the sound queue), then converted every sample decoded:
    # with the queue nearly full it wrote past the end, into the next heap block. mov w1, w25 -> mov w1, w24
    0x70005918F4: (0x2A1903E1, 0x2A1803E1),
    # The movie library may read the stream before the reader's thread has made its queue; an empty queue counted as
    # full (0 - 0 - 1, unsigned), and it copied from address 0. The queue's size is now set last (0x700017f9f0), and
    # the reader's two tests are signed, so it waits.
    0x700017FA14: (0xB9000A60, 0x945CCBBF),  # bl malloc
    0x700017FA18: (0x945CCBBE, 0xF9000260),  # str x0, [x19]
    0x700017FA1C: (0x91003268, 0x91004269),  # add x9, x19, #0x10
    0x700017FA20: (0xF9000260, 0x91003268),  # add x8, x19, #0xc
    0x700017FA28: (0xB9400A68, 0x889FFD34),  # stlr w20, [x9]
    0x700017FA2C: (0x51000508, 0x11000688),  # add w8, w20, #1
    0x700017FA30: (0x91004269, 0x9100226A),  # add x10, x19, #8
    0x700017FA34: (0x889FFD28, 0x889FFD48),  # stlr w8, [x10]
    0x7000594504: (0x54000182, 0x5400018A),  # b.hs -> b.ge
    0x7000594530: (0x54FFFF23, 0x54FFFF2B),  # b.lo -> b.lt
}
PATCHES = {0x70005918F4: lambda gen, a: "c->x[1] = (uint32_t)c->x[24];"}
