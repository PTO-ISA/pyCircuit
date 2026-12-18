"""Fixed geometry and protocol timing of WSE-Lite."""

ROWS = 5
COLS = 8
NODES = 40
LINKS = 134
ROUTE_BITS = 80
FIFO_DEPTH = 4
LINK_LATENCY = 1
MIN_ARM = 8

# PR393 baseline wire format: 10 B P/L, 1 B opcode/reduction, 1 B epoch.
LINK_BYTES = 64
HEADER_BYTES = 12
PAYLOAD_BYTES = 52
