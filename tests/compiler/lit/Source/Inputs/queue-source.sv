`include "queue_source_widths.svh"

module tb;
  logic pyc_7079635f636c6b = 0;
  logic pyc_7079635f727374 = 1;
  logic valid = 0;
  logic take = 0;
  logic [`Q4_INPUT_BITS-1:0] data = 0;
  wire [`Q4_OUTPUT_BITS-1:0] result;
`ifdef Q4_OUTPUT_VALIDITY
  wire pyc_5f5f7079635f76616c69645f6f75745f30;
`endif
`ifdef Q4_MANAGED
  logic [2:0] pyc_phase = 0;
  logic pyc_root_commit_ok = 0;
  wire pyc_check_complete;
  wire pyc_sampling_error;
  wire pyc_local_error;
  logic failed = 0;

  task automatic host_reset;
    pyc_phase=4; #1;
    pyc_root_commit_ok=1; pyc_phase=2; #1;
    pyc_phase=0; pyc_root_commit_ok=0; failed=0; #1;
  endtask

  task automatic prepare_row;
    pyc_phase=1; #1;
    // Freeze permission from the complete prepared error channel before Xfer.
    pyc_root_commit_ok=(pyc_check_complete === 1'b1 &&
                        pyc_sampling_error === 1'b0 &&
                        pyc_local_error === 1'b0);
  endtask

  task automatic checked_row(input integer index, input logic clk, rst, push, pop,
      input logic [`Q4_INPUT_BITS-1:0] token,
      input logic [`Q4_OUTPUT_BITS-1:0] expected,
      input logic expected_failure, reset_host);
    pyc_7079635f636c6b=clk; pyc_7079635f727374=rst;
    valid=push; take=pop; data=token; #1;
    if (reset_host) begin
      host_reset();
      $display("HOST_RESET %0d",index);
    end
    if (failed) begin
      if (!expected_failure) $fatal(1,"unlabeled recovery row %0d",index);
      $display("FAILED %0d",index);
    end else begin
      prepare_row();
      if (expected_failure) begin
        if (pyc_check_complete !== 1'b1 ||
            (pyc_sampling_error !== 1'b1 && pyc_local_error !== 1'b1) ||
            pyc_root_commit_ok !== 1'b0)
          $fatal(1,"missing queue failure row %0d",index);
        pyc_phase=3; #1; failed=1;
        $display("FAILED %0d",index);
      end else begin
        if (pyc_check_complete !== 1'b1 ||
            pyc_sampling_error !== 1'b0 || pyc_local_error !== 1'b0 ||
            pyc_root_commit_ok !== 1'b1
`ifdef Q4_OUTPUT_VALIDITY
            || pyc_5f5f7079635f76616c69645f6f75745f30 !== 1'b1
`endif
            || result !== expected)
          $fatal(1,"queue successful sample row %0d failed",index);
        pyc_phase=2; #1;
        $display("WORK %0d",index);
      end
      pyc_phase=0; pyc_root_commit_ok=0; #1;
    end
  endtask

`ifdef Q6_DEAD_FAILURE
  task automatic age_queue(input logic clock, expect_error);
    pyc_7079635f636c6b=clock; #1;
    prepare_row();
    if (pyc_check_complete !== 1'b1 || pyc_sampling_error !== 1'b0 ||
        pyc_local_error !== expect_error || pyc_root_commit_ok !== !expect_error)
      $fatal(1, "unexpected dead Queue sample status");
    if (expect_error) begin
      pyc_phase=3; #1;
      $fatal(1, "DEAD queue rejected effective unknown pop");
    end
    pyc_phase=2; #1;
    pyc_phase=0; pyc_root_commit_ok=0; #1;
  endtask
`endif
`endif

`ifdef Q4_MAPPING
  wire ready;
  wire available;
  wire [`Q4_INPUT_BITS-1:0] head;
  assign result = {ready, available, head};
`endif
  pyc_root dut(.*);

  initial begin
    #1;
`ifdef Q4_MANAGED
    pyc_7079635f727374=0; #1;
    host_reset();
`else
    pyc_7079635f636c6b=1; #1;
    pyc_7079635f636c6b=0;
    pyc_7079635f727374=0; #1;
`endif
`ifdef Q6_DEAD_FAILURE
`ifdef Q4_MANAGED
    age_queue(0, 0);
    valid = 1;
    data = 71;
    age_queue(1, 0); // E0 birth in the unobserved queue.
    valid = 1'bx;
    take = 1'bz;
    age_queue(0, 0);
    age_queue(1, 0); // E1 full waiting: masked unknown controls.
    age_queue(0, 0);
    age_queue(1, 0); // E2 maturity must occur despite dead outputs.
    age_queue(0, 0);
    $display("DEAD queue maturity completed");
    age_queue(1, 1); // E3 effective unknown pop must reject.
`else
    valid=1;
    data=71;
    pyc_7079635f636c6b=1; #1; // E0 birth in the unobserved queue.
    pyc_7079635f636c6b=0; #1;
    valid=1'bx;
    take=1'bz;
    pyc_7079635f636c6b=1; #1; // E1 full waiting: masked unknown controls.
    pyc_7079635f636c6b=0; #1;
    pyc_7079635f636c6b=1; #1; // E2 maturity must occur despite dead outputs.
    pyc_7079635f636c6b=0; #1;
    $display("DEAD queue maturity completed");
    pyc_7079635f636c6b=1; #1; // E3 effective unknown pop must reject.
    $fatal(1, "dead queue failed to age");
`endif
`else
    `include "queue_source_rows.svh"
    $finish;
`endif
  end
endmodule
