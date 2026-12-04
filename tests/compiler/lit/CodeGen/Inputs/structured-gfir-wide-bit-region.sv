module tb;
  logic pyc_7079635f636c6b = 0, pyc_7079635f727374 = 0;
  logic [72:0] lhs = 0, rhs = 0;
  logic [128:0] base = 0;
  logic pick = 0, store = 0, permit = 0;
  wire [128:0] previous, preview;
  wire [72:0] window;
  wire less;
  logic [2:0] pyc_phase = 0;
  logic pyc_root_commit_ok = 0;
  wire pyc_check_complete, pyc_sampling_error, pyc_local_error;
  pyc_root dut(.*);

  string path;
  integer fd, count = 0, ok;
  logic [128:0] expected_previous, expected_preview;
  logic [72:0] expected_window;
  logic expected_less;
  bit accepted;
  initial begin
    if (!$value$plusargs("rows=%s", path)) $fatal(1, "missing rows");
    fd = $fopen(path, "r");
    if (!fd) $fatal(1, "cannot open rows");
    pyc_phase = 4; #1;
    pyc_root_commit_ok = 1;
    pyc_phase = 2; #1;
    pyc_phase = 0;
    pyc_root_commit_ok = 0; #1;
    while (!$feof(fd)) begin
      if ($fscanf(fd, "%b %b %b %b %b %b %b %b %b %b %b %b %d\n",
                  pyc_7079635f636c6b, pyc_7079635f727374, lhs, rhs, base,
                  pick, store, permit, expected_previous, expected_preview,
                  expected_window, expected_less, ok) != 13)
        $fatal(1, "invalid row");
      #1; pyc_phase = 1; #1;
      if (previous !== expected_previous || preview !== expected_preview ||
          window !== expected_window || less !== expected_less)
        $fatal(1, "output mismatch at row %0d", count);
      accepted = pyc_check_complete === 1'b1 && pyc_sampling_error === 1'b0 &&
                 pyc_local_error === 1'b0;
      if (accepted !== 1'(ok)) $fatal(1, "check mismatch at row %0d", count);
      if (ok) begin
        pyc_root_commit_ok = 1;
      end else begin
        pyc_phase = 3; #1;
      end
      pyc_phase = 2; #1;
      pyc_phase = 0;
      pyc_root_commit_ok = 0; #1;
      count = count + 1;
    end
    if (count == 0) $fatal(1, "missing samples");
    $fclose(fd);
    $finish;
  end
endmodule
