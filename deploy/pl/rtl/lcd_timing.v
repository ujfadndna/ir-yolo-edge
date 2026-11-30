`timescale 1ns / 1ps
// lcd_timing：DE 模式时序（ATK-4384：H_TOTAL 1056 / V_TOTAL 525；HS/VS 由顶层拉高，本模块只出 DE 与像素）
// 参数对齐官方例程 lcd_driver.v 的 4384 组：H_SYNC=128 H_BACK=88 DISP=800 FRONT=40；V_SYNC=2 V_BACK=33 DISP=480 FRONT=10
module lcd_timing #(
    parameter H_DE_START = 216,   // 128 + 88
    parameter H_DISP     = 800,
    parameter H_TOTAL    = 1056,
    parameter V_DE_START = 35,    // 2 + 33
    parameter V_DISP     = 480,
    parameter V_TOTAL    = 525
)(
    input  wire       pixel_clk,
    input  wire       reset,
    output reg  [7:0] r_out,
    output reg  [7:0] g_out,
    output reg  [7:0] b_out,
    output wire       de_out
);
    reg [10:0] hx = 0;
    reg [10:0] vy = 0;
    wire de_wire = (hx >= H_DE_START) && (hx < H_DE_START + H_DISP)
                && (vy >= V_DE_START) && (vy < V_DE_START + V_DISP);
    assign de_out = de_wire;

    wire [10:0] px = hx - H_DE_START;

    always @(posedge pixel_clk) begin
        if (reset) begin
            hx <= 0;
            vy <= 0;
        end else if (hx == H_TOTAL - 1) begin
            hx <= 0;
            vy <= (vy == V_TOTAL - 1) ? 0 : vy + 1;
        end else begin
            hx <= hx + 1;
        end
    end

    // 彩条：有效区内按列段取色（每 64px 一段，8 色循环）
    always @(posedge pixel_clk) begin
        if (de_wire) begin
            case (px[9:7])
                3'd0: begin r_out <= 8'd255; g_out <= 8'd0;   b_out <= 8'd0;   end
                3'd1: begin r_out <= 8'd0;   g_out <= 8'd255; b_out <= 8'd0;   end
                3'd2: begin r_out <= 8'd0;   g_out <= 8'd0;   b_out <= 8'd255; end
                3'd3: begin r_out <= 8'd255; g_out <= 8'd255; b_out <= 8'd0;   end
                3'd4: begin r_out <= 8'd0;   g_out <= 8'd255; b_out <= 8'd255; end
                3'd5: begin r_out <= 8'd255; g_out <= 8'd0;   b_out <= 8'd255; end
                3'd6: begin r_out <= 8'd255; g_out <= 8'd255; b_out <= 8'd255; end
                3'd7: begin r_out <= 8'd32;  g_out <= 8'd32;  b_out <= 8'd32;   end
            endcase
        end
    end
endmodule
