module tb;
  logic pyc_7079635f636c6b=0, pyc_7079635f727374=1;
  logic left_enable=0, right_enable=0, index=0;
  logic [4:0] value=0;
  wire [331:0] result;
  logic [2:0] pyc_phase=0;
  logic pyc_root_commit_ok=0;
  wire pyc_check_complete, pyc_sampling_error, pyc_local_error;
  pyc_root dut(.*);
  int owner[2], payload[2][2], ready[2][2], expected[25], actual[25];
  logic [23:0] box_words[2];
  bit box_flags[2];
  bit prior_clock=0;

  function automatic int field(input logic [45:0] child,input int ordinal);
    case(ordinal)
      0:return int'(child[45:41]); 1:return int'(child[40:36]);
      2:return int'(child[35]); 3:return int'(child[34]);
      4:return int'(child[33:29]); 5:return int'(child[28:24]);
      6:return int'(child[23:19]); 7:return int'(child[18:14]);
      8:return int'(child[13:9]); 9:return int'(child[8:5]);
      10:return int'(child[4:0]); default:return -1;
    endcase
  endfunction
  task automatic work_sample;
    #1; pyc_phase=1; #1;
    if(pyc_check_complete !== 1'b1 || pyc_sampling_error !== 1'b0 ||
       pyc_local_error !== 1'b0)
      $fatal(1,"defaults Work/check failed before observation");
  endtask
  task automatic commit_sample;
    pyc_root_commit_ok=(pyc_check_complete===1'b1 &&
                       pyc_sampling_error===1'b0 && pyc_local_error===1'b0);
    if(pyc_root_commit_ok !== 1'b1)$fatal(1,"defaults commit without successful checks");
    pyc_phase=2; #1; pyc_phase=0; pyc_root_commit_ok=0; #1;
  endtask
  task sample_row(input bit clk,rst,left,right,idx,input int data);
    left_enable=left;right_enable=right;index=idx;value=5'(data);pyc_7079635f727374=rst;pyc_7079635f636c6b=clk;
    for(int side=0;side<2;side++)begin
      expected[side*11]=owner[side];
      expected[side*11+1]=(side ? right : left) ? data : owner[side];
      expected[side*11+2]=0;expected[side*11+3]=(side ? right : left) ? 0 : ready[side][idx];expected[side*11+4]=0;
      expected[side*11+5]=payload[side][idx];expected[side*11+6]=payload[side][idx ^ 1];
      expected[side*11+7]=0;expected[side*11+8]=data;expected[side*11+9]=9;
      expected[side*11+10]=owner[side];
    end
    expected[22]=(expected[1]+3)%32;expected[23]=(expected[1]+6)%32;
    expected[24]=(expected[12]+6)%32;
    work_sample();
    for(int f=0;f<11;f++)begin
      actual[f]=field(result[331:286],f);actual[f+11]=field(result[285:240],f);
    end
    actual[22]=int'(result[239:235]);actual[23]=int'(result[234:230]);actual[24]=int'(result[229:225]);
    for(int f=0;f<25;f++)if(actual[f]!==expected[f])
      $fatal(1,"defaults oracle field %0d got %0d expected %0d",f,actual[f],expected[f]);
    // Word:u5/u3; three MSB-first elements; trailing Box.flag:u1.
    if(result[224:200] !== {24'h192a3c,1'b1}) $fatal(1,"saved Table snapshot");
    if(result[199:175] !== {5'(data),3'd1,16'h2a3c,left})
      $fatal(1,"indexed local Table update lost a sibling field or row");
    if(result[174:150] !== {5'(data),3'd6,5'd9,3'd1,5'd21,3'd3,left})
      $fatal(1,"whole Table replacement");
    if(result[149:125] !== (left ? {5'(data),3'd6,5'd9,3'd1,5'd21,3'd3,1'b1} : {24'h192a3c,1'b1}))
      $fatal(1,"selected Table snapshot");
    if(result[124:100] !== 25'd0 || result[99:75] !== {24'h192a3c,1'b1})
      $fatal(1,"contextual zero versus Table default");
    if(result[74:50] !== {box_words[idx],box_flags[idx]}) $fatal(1,"saved Table entry");
    if(result[49:25] !== (left ? {5'(data),3'd6,5'd9,3'd1,5'd21,3'd3,1'b0} : {box_words[idx],box_flags[idx]}))
      $fatal(1,"whole Table entry proposal");
    if(result[24:0] !== {box_words[idx ^ 1],box_flags[idx ^ 1]}) $fatal(1,"untouched Table entry");
    $write("WORK");for(int f=0;f<25;f++)$write(" %0d",actual[f]);$write("\n");
    commit_sample();
    if(clk && !prior_clock)begin
      if(rst)begin for(int side=0;side<2;side++)begin owner[side]=0;box_words[side]=24'h192a3c;box_flags[side]=1;
        for(int item=0;item<2;item++)begin payload[side][item]=7;ready[side][item]=1;end end end
      else begin for(int side=0;side<2;side++)if(side ? right : left)begin
        owner[side]=data;payload[side][idx]=data;ready[side][idx]=0;end
        if(left)begin box_words[idx]={5'(data),3'd6,5'd9,3'd1,5'd21,3'd3};box_flags[idx]=0;end
      end
    end
    prior_clock=clk;
  endtask
  initial begin
    for(int side=0;side<2;side++)begin owner[side]=0;box_words[side]=24'h192a3c;box_flags[side]=1;
      for(int item=0;item<2;item++)begin payload[side][item]=7;ready[side][item]=1;end end
    // Match native Reset/Xfer before the unchanged 72 Work vectors.
    pyc_phase=4;pyc_root_commit_ok=1;#1;
    pyc_phase=2;#1;pyc_phase=0;pyc_root_commit_ok=0;
    pyc_7079635f727374=0;#1;
    for(int n=0;n<64;n++)sample_row(1'(n%2),n==31,n%3!=0,n%5<2,1'((n/2)%2),(n*7+13)%32);
    sample_row(1,0,1,0,0,17);sample_row(1,0,0,1,1,29);
    sample_row(0,0,1,1,0,11);sample_row(0,0,0,1,1,19);
    sample_row(1,0,1,1,0,31);sample_row(1,0,1,1,1,23);
    sample_row(0,0,0,0,0,0);sample_row(1,0,0,0,1,0);
    $finish;
  end
endmodule
