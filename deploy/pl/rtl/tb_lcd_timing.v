`timescale 1ns / 1ps
// tb_lcd_timing：DE 模式时序断言（4384：行总 1056，每行有效 800；帧总 525 行，有效 480 行）
module tb_lcd_timing;
    reg clk = 0;
    always #20 clk = ~clk;  // 25MHz

    reg reset = 1;
    wire [7:0] r, g, b;
    wire de;

    lcd_timing #(
        .H_DE_START(216), .H_DISP(800), .H_TOTAL(1056),
        .V_DE_START(35),  .V_DISP(480), .V_TOTAL(525)
    ) dut (
        .pixel_clk(clk), .reset(reset),
        .r_out(r), .g_out(g), .b_out(b),
        .de_out(de)
    );

    integer de_high = 0, lines = 0, errors = 0;
    integer pixels = 0;

    initial begin
        reset = 1;
        #200;
        reset = 0;
    end

    localparam TOTAL_CYCLES = 3 * 525 * 1056;
    reg done = 0;
    always @(posedge clk) begin
        if (!reset) begin
            pixels = pixels + 1;
            if (pixels == TOTAL_CYCLES) done = 1;
            if (de) begin
                de_high = de_high + 1;
            end else if (de_high > 0) begin
                lines = lines + 1;
                if (de_high != 800) begin
                    errors = errors + 1;
                    $display("FAIL line %0d: de width=%0d expect 800", lines, de_high);
                end
                de_high = 0;
            end
        end
    end

    initial begin
        #200000;
        wait(done);
        if (errors == 0 && lines >= 3 * 480 - 2 && lines <= 3 * 480 + 2)
            $display("SIM_PASS lcd_timing de_lines=%0d (3x480) de_err=%0d pixels=%0d", lines, errors, pixels);
        else
            $display("SIM_FAIL lcd_timing de_lines=%0d de_err=%0d pixels=%0d", lines, errors, pixels);
        $finish;
    end
endmodule
