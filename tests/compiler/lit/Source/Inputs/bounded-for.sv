module tb;
  logic pyc_7079635f636c6b=0,pyc_7079635f727374=0;
  logic [2:0] pyc_phase=0;
  logic pyc_root_commit_ok=0;
  wire pyc_check_complete,pyc_sampling_error,pyc_local_error;
  `include "bounded-for-vectors.svh"
  wire pyc_5f5f7079635f76616c69645f6f75745f30;
  pyc_root dut(.*);
  initial begin
    for (integer row = 0; row < row_count; row = row + 1) begin
`ifndef BOUNDED_FOR_FOUR_STATE
      if (known_row(row)) begin
`endif
      drive(row);
      #1;
      if (result !== golden(row))
        $fatal(1, "bounded-for row %0d: got %b expected %b", row, result,
               golden(row));
      $display("WORK %0d %b", row, result);
`ifndef BOUNDED_FOR_FOUR_STATE
      end
`endif
    end
    $finish;
  end
endmodule
