// SPDX-License-Identifier: BSD-3-Clause
module tb;
  logic clk = 0, reset = 1;
  logic [2:0] raw = 0;
  logic [7:0] data = 0;
  wire [7:0] tag, checksum;
  wire [23:0] rows;
  wire in_range;
  logic [39:0] committed = {5{8'h51}};

  pyc_root dut(.pyc_7079635f636c6b(clk), .pyc_7079635f727374(reset),
               .raw, .data, .tag, .rows, .checksum, .in_range);

  task automatic step(input logic [2:0] index, input logic [7:0] value,
                      input logic [39:0] expected);
    raw = index; data = value;
    #1;
    if ({tag, rows, checksum} !== committed)
      $fatal(1, "unexpected pre-edge state for index %b", index);
    clk = 1;
    #1;
    if ({tag, rows, checksum} !== expected)
      $fatal(1, "unexpected state after index %b: %b", index, {tag, rows, checksum});
    committed = expected;
    clk = 0;
  endtask

  initial begin
    #1; clk = 1; #1; clk = 0; reset = 0;
    step(3'b111, 8'h57, 40'h575157516f);
    if (in_range !== 1'b0) $fatal(1, "out-of-range raw lookup");
    step(3'bz00, 8'h52, 40'h525257516a);
    step(3'b10x, 8'h55, {8'h55, 8'b01010xxx, 8'b010101x1, 8'h51, 8'h6d});
    step(3'b10z, 8'h51, {8'h51, 8'b01010xxx, 8'b01010xx1, 8'h51, 8'h69});
    step(3'b000, 8'hf0, {8'hf0, 8'hf0, 8'b01010xx1, 8'h51, 8'hc8});
    $finish;
  end
endmodule
