module tb;
  logic clk = 0, rst;
  logic [7:0] delta, model[5];
  logic [2:0] index;
  wire [7:0] q, last;
  logic [7:0] lastModel = 7;
  pyc_root dut(.pyc_7079635f636c6b(clk), .pyc_7079635f727374(rst), .delta, .index, .q, .last);
  initial begin
    rst = 1; delta = 0; index = 0; #1; clk = 1; #1; clk = 0;
    for (int r=0; r<5; ++r) model[r]=7;
    for (int tick=0; tick<31; ++tick) begin
      index = tick % 7; delta = tick == 12 ? 8'hzz : 8'(37*tick+5);
      rst = tick == 19; #1;
      if (last !== lastModel || q !== (index < 5 ? model[index] : 8'hxx)) $fatal(1, "tick %0d, q %h last %h, expected %h %h", tick, q, last, model[index], lastModel);
      clk = 1;
      if (last !== lastModel || q !== (index < 5 ? model[index] : 8'hxx)) $fatal(1, "sample before commit");
      lastModel = rst ? 8'd7 : delta;
      for (int r=0; r<5; ++r) model[r] = rst ? 8'd7 : (model[r]+delta)^8'(r);
      #1; clk = 0;
    end
    $finish;
  end
endmodule
