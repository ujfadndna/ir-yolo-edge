`timescale 1ns / 1ps
// lcd_top v2：彩条 → BRAM 帧存扫描。BRAM 双口：口A=GP0 AXI BRAM ctrl(100M)，口B=扫描(25M)
module lcd_top(
    input  wire        sys_clk,    // 50MHz (U18)
    input  wire        sys_rst_n,  // 复位按键 (N16)
    input  wire [31:0] br_dout,    // blk_mem_gen 口B 读出
    output wire        br_en,
    output wire [14:0] br_addr,
    output wire        pixel_clk,  // 25MHz，BD 里接 blk_mem_gen clkb
    output wire [23:0] lcd_rgb,
    output wire        lcd_hs,
    output wire        lcd_vs,
    output wire        lcd_de,
    output wire        lcd_bl,
    output wire        lcd_rst,
    output wire        lcd_clk,
    output wire [10:0] dbg_row,     // ILA 数据探针：帧内显示行
    output wire        dbg_trig,    // ILA 触发：首窗口行起点脉冲
    output wire [2:0]  tmds_data_p, // DVI-D 直出（HDMI 采集调试链路）
    output wire [2:0]  tmds_data_n,
    output wire        tmds_clk_p,
    output wire        tmds_clk_n
);
    reg clk_25m = 1'b0;
    always @(posedge sys_clk) clk_25m <= ~clk_25m;
    wire pclk_i;
    BUFG u_pixbufg (.I(clk_25m), .O(pclk_i));
    assign pixel_clk = pclk_i;
    wire dvi_hs, dvi_vs;

    reg [22:0] por_cnt = 0;
    always @(posedge pclk_i) if (por_cnt < {23{1'b1}}) por_cnt <= por_cnt + 1;
    wire por = (por_cnt < 23'h300000);
    reg rst_n1 = 1'b0, rst_n2 = 1'b0;
    always @(posedge pclk_i) begin
        rst_n1 <= sys_rst_n & ~por;
        rst_n2 <= rst_n1;
    end
    wire reset = !rst_n2;

    // VGA 640×480@60（25MHz→59.5Hz）：采集棒 CEA/VESA 可识别模式；窗口 512×384 居中 (64,48)
    lcd_frame #(
        .H_DE_START(144),
        .H_DISP(640),
        .H_TOTAL(800),
        .WIN_X0(64),
        .H_SYNC(96),
        .V_SYNC(2)
    ) u_frame (
        .pixel_clk(pclk_i),
        .reset(reset),
        .br_en(br_en),
        .br_addr(br_addr),
        .br_dout(br_dout),
        .de_out(lcd_de),
        .r_out(lcd_rgb[23:16]),
        .g_out(lcd_rgb[15:8]),
        .b_out(lcd_rgb[7:0]),
        .dbg_row(dbg_row),
        .dbg_trig(dbg_trig),
        .hsync(dvi_hs),
        .vsync(dvi_vs)
    );

    assign lcd_hs = 1'b1;
    assign lcd_vs = 1'b1;
    assign lcd_bl = 1'b1;
    assign lcd_rst = 1'b1;

    ODDR #(.DDR_CLK_EDGE("SAME_EDGE")) u_clkout (
        .Q(lcd_clk), .C(pclk_i), .CE(1'b1), .D1(1'b1), .D2(1'b0), .R(1'b0), .S(1'b0)
    );

    // DVI-D 直出：与 LCD 同源像素数据（采集棒调试链路）
    dvi_tx u_dvi (
        .clk_25m(pclk_i),
        .reset(reset),
        .rgb(lcd_rgb),
        .de(lcd_de),
        .hsync(dvi_hs),
        .vsync(dvi_vs),
        .tmds_data_p(tmds_data_p),
        .tmds_data_n(tmds_data_n),
        .tmds_clk_p(tmds_clk_p),
        .tmds_clk_n(tmds_clk_n)
    );
endmodule
