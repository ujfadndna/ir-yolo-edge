`timescale 1ns / 1ps
// tb_lcd_frame v2：真实帧存 + 全帧逐像素比对（P0/P2 共用，模式由期望帧 memh 决定）
// 输入（CWD 相对路径，xsim Windows 下不用 plusarg）：
//   frame.memh    24576×32bit 帧存（lcd_ref.py bin2memh 生成）
//   expected.memh 196608×24bit 期望面板窗口帧 RGB888（lcd_ref.py expect 生成，按窗口光栅序）
// 判据：3 帧内窗口像素 589,824 个全查，errors=0 → SIM_PASS；否则 SIM_FAIL + 首差异坐标
module tb_lcd_frame;
    reg clk = 0;
    always #20 clk = ~clk;  // 25MHz

    reg reset = 1;
    wire br_en;
    wire [14:0] br_addr;
    wire [31:0] br_dout;
    wire de;
    wire [7:0] r, g, b;

    reg [31:0] mem [0:24575];
    reg [23:0] exp [0:196607];
    reg [31:0] dout_q = 0;
    always @(posedge clk) if (br_en) dout_q <= mem[br_addr];  // 与 blk_mem 读延迟一致
    assign br_dout = dout_q;

    initial $readmemh("frame.memh", mem);
    initial $readmemh("expected.memh", exp);

    lcd_frame u_frame (
        .pixel_clk(clk), .reset(reset),
        .br_en(br_en), .br_addr(br_addr), .br_dout(br_dout),
        .de_out(de), .r_out(r), .g_out(g), .b_out(b)
    );

    integer errors = 0, checked = 0, falls = 0, bad_lines = 0;
    integer px = 0, vrow = 0, frow = 0, idx = 0;
    reg de_q = 0;
    reg [23:0] got;
    integer fw = -1, fy = -1, fn = -1;
    reg [23:0] fg = 0, fe = 0;

    always @(posedge clk) begin
        if (!reset) begin
            de_q <= de;
            if (de) begin
                px = de_q ? px + 1 : 0;
                frow = vrow % 480;
                if (px >= 144 && px < 656 && frow >= 48 && frow < 432) begin
                    idx = (frow - 48) * 512 + (px - 144);
                    got = {r, g, b};
                    checked = checked + 1;
                    if (got !== exp[idx]) begin
                        errors = errors + 1;
                        if (fw < 0) begin
                            fw = px - 144; fy = frow - 48; fn = vrow / 480;
                            fg = got; fe = exp[idx];
                        end
                    end
                end
            end else if (de_q) begin
                if (px != 799) begin
                    bad_lines = bad_lines + 1;
                    if (bad_lines <= 5) $display("BAD_LINE %0d width=%0d", vrow, px + 1);
                end
                falls = falls + 1;
                vrow = vrow + 1;
            end
        end
    end

    initial begin
        #200;
        reset = 0;
        wait (falls == 3 * 480);
        #1000;
        $display("FIRSTDIFF wx=%0d wy=%0d frame=%0d got=%06h exp=%06h", fw, fy, fn, fg, fe);
        if (errors == 0 && checked == 3 * 384 * 512 && bad_lines == 0)
            $display("SIM_PASS lcd_frame checked=%0d errors=0 bad_lines=0", checked);
        else
            $display("SIM_FAIL lcd_frame checked=%0d (expect %0d) errors=%0d bad_lines=%0d",
                     checked, 3 * 384 * 512, errors, bad_lines);
        $finish;
    end
endmodule
