`timescale 1ns / 1ps
// dvi_tx：DVI-D TMDS 发送器（FPGA 直出，ATK 领航者 J20/K19/G19/J18）。
// 输入：像素域 rgb/de（与 LCD 扫描同一数据源，800×480@60 DE 模式，hs/vs 恒高）。
// 结构：3× TMDS 8b/10b 编码器（fpga4fun 结构）→ 3× OSERDESE2(DDR,10:1,125M 串钟/25M 装载) 主从级联 → OBUFDS；
//       时钟通道：25MHz 像素钟经 ODDR → OBUFDS。
module dvi_tx(
    input  wire        clk_25m,     // 25MHz 像素钟（toggle+BUFG，数据域）
    input  wire        reset,       // 高有效（por）
    input  wire [23:0] rgb,         // 像素数据（DE 模式，空白期值任意）
    input  wire        de,          // 显示使能
    input  wire        hsync,       // HSYNC 电平（负极性：脉冲窗内 0）
    input  wire        vsync,
    output wire [2:0]  tmds_data_p,
    output wire [2:0]  tmds_data_n,
    output wire        tmds_clk_p,
    output wire        tmds_clk_n
);
    wire mmcm_lock;
    wire mmcm_fb;
    wire clk_125m;

    // ---- MMCM：25M → 125M 串化时钟（相位对齐输入，与数据域同源）----
    MMCME2_BASE #(
        .BANDWIDTH("OPTIMIZED"),
        .CLKIN1_PERIOD(40.0),
        .CLKFBOUT_MULT_F(25.0),     // VCO = 625MHz
        .DIVCLK_DIVIDE(1),
        .CLKOUT0_DIVIDE_F(5.0),     // 125MHz
        .STARTUP_WAIT("FALSE")
    ) u_mmcm (
        .CLKIN1(clk_25m), .CLKFBIN(mmcm_fb), .CLKFBOUT(mmcm_fb), .CLKFBOUTB(),
        .CLKOUT0(clk_125m), .CLKOUT0B(), .CLKOUT1(), .CLKOUT1B(),
        .CLKOUT2(), .CLKOUT3(), .CLKOUT4(), .CLKOUT5(), .CLKOUT6(),
        .LOCKED(mmcm_lock),
        .PWRDWN(1'b0), .RST(reset)
    );
    reg ser_rst = 1'b1;
    always @(posedge clk_125m) ser_rst <= reset | ~mmcm_lock;

    genvar ch;
    generate
        for (ch = 0; ch < 3; ch = ch + 1) begin : lane
            // ---- TMDS 编码器（像素域）----
            reg [9:0] q_out = 10'b1101010100;  // 空白控制码
            reg [3:0] acc = 4'b0000;           // DC 平衡累计（4 位环绕，acc[3]=符号）
            wire [7:0] d = rgb[8*ch +: 8];
            wire [3:0] n1d = d[0]+d[1]+d[2]+d[3]+d[4]+d[5]+d[6]+d[7];
            wire [1:0] ctl = (ch == 0) ? {vsync, hsync} : 2'b00;  // ch0=CTL1..0={V,HS}，负极性
            reg [9:0] token;
            always @(*) begin
                case (ctl)
                    2'b01: token = 10'b0010101011;
                    2'b10: token = 10'b0101010100;
                    2'b11: token = 10'b1010101011;
                    default: token = 10'b1101010100;
                endcase
            end
            reg [7:0] q_m;
            reg [3:0] n1q;
            reg decision;
            integer i;
            always @(posedge clk_25m) begin
                if (reset) begin
                    q_out <= 10'b1101010100;
                    acc <= 4'b0000;
                end else if (!de) begin
                    q_out <= token;  // 消隐期控制码，acc 冻结（DVI：控制期不动平衡计数）
                end else begin
                    // stage 1：最小跳变
                    q_m[0] = d[0];
                    for (i = 1; i < 8; i = i + 1) begin
                        if (n1d > 4 || (n1d == 4 && d[0] == 0))
                            q_m[i] = ~(q_m[i-1] ^ d[i]);
                        else
                            q_m[i] = (q_m[i-1] ^ d[i]);
                    end
                    // stage 2：DC 平衡（fpga4fun 结构，acc 4 位环绕）
                    n1q = q_m[0]+q_m[1]+q_m[2]+q_m[3]+q_m[4]+q_m[5]+q_m[6]+q_m[7];
                    decision = (n1q > 4) || (n1q == 4 && acc[3]);
                    q_out[9]   <= decision;
                    q_out[8]   <= decision ^ q_m[7];
                    q_out[7:0] <= decision ? ~q_m[7:0] : q_m[7:0];
                    acc <= decision ? acc + ((8 - n1q) - n1q + 2) : acc + (n1q - (8 - n1q) - 2);
                end
            end

            // ---- 10:1 DDR 串化（主从级联；先发 q_out[0]）----
            wire serial_o;
            wire [1:0] slave_shift;
            OSERDESE2 #(
                .DATA_WIDTH(10),
                .TRISTATE_WIDTH(1), .SERDES_MODE("SLAVE")
            ) u_ser_slave (
                .CLK(clk_125m), .CLKDIV(clk_25m), .OCE(1'b1), .RST(ser_rst),
                .D1(q_out[0]), .D2(q_out[1]), .D3(1'b0), .D4(1'b0),
                .OQ(), .TQ(),
                .T1(1'b0), .T2(1'b0), .T3(1'b0), .T4(1'b0),
                .SHIFTIN1(1'b0), .SHIFTIN2(1'b0),
                .SHIFTOUT1(slave_shift[0]), .SHIFTOUT2(slave_shift[1])
            );
            OSERDESE2 #(
                .DATA_WIDTH(10),
                .TRISTATE_WIDTH(1), .SERDES_MODE("MASTER")
            ) u_ser_master (
                .CLK(clk_125m), .CLKDIV(clk_25m), .OCE(1'b1), .RST(ser_rst),
                .D1(q_out[2]), .D2(q_out[3]), .D3(q_out[4]), .D4(q_out[5]),
                .D5(q_out[6]), .D6(q_out[7]), .D7(q_out[8]), .D8(q_out[9]),
                .OQ(serial_o), .TQ(),
                .T1(1'b0), .T2(1'b0), .T3(1'b0), .T4(1'b0),
                .SHIFTIN1(slave_shift[0]), .SHIFTIN2(slave_shift[1]),
                .SHIFTOUT1(), .SHIFTOUT2()
            );
            OBUFDS #(.IOSTANDARD("TMDS_33")) u_obuf (.I(serial_o), .O(tmds_data_p[ch]), .OB(tmds_data_n[ch]));
        end
    endgenerate

    // ---- 时钟通道：25MHz 像素钟经 ODDR ----
    wire clk_serial;
    ODDR #(.DDR_CLK_EDGE("SAME_EDGE")) u_clk_oddr (
        .Q(clk_serial), .C(clk_25m), .CE(1'b1), .D1(1'b1), .D2(1'b0), .R(1'b0), .S(1'b0)
    );
    OBUFDS #(.IOSTANDARD("TMDS_33")) u_clk_obuf (.I(clk_serial), .O(tmds_clk_p), .OB(tmds_clk_n));
endmodule
