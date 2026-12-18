"""PGAS virtual channels share one 64-byte physical link per direction."""

FIFO_DEPTH = 4
LINK_LATENCY = 1
PAYLOAD_BYTES = 52  # 64 bytes per flit including a 12-byte header
