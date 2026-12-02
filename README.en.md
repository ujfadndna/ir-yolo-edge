# ir-yolo-edge: Infrared Object Detection Running Entirely on an FPGA

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Vivado / Vitis HLS 2020.2](https://img.shields.io/badge/Vivado%20%2F%20HLS-2020.2-8A2BE2)](https://www.amd.com/en/products/software/adaptive-socs-and-fpga/vivado.html)
[![Device](https://img.shields.io/badge/Device-Zynq--7020%20(xc7z020)-blue)](https://www.amd.com/en/products/adaptive-socs-and-fpga/soc/zynq-7000.html)
[![Board](https://img.shields.io/badge/Board%20measured-204.6%20ms%20%2F%204.89%20FPS-green)](docs/full_pl_report.md)
[![中文](https://img.shields.io/badge/README-中文-blue)](README.md)

> At night, ordinary cameras cannot see people in the dark — thermal cameras can.
> This project puts the **whole YOLOv8n network into the logic fabric of a single Zynq-7020** and detects
> pedestrians, cars, motorcycles, trucks, buses and lamps on infrared frames — entirely on the edge device, no cloud.

![demo](docs/demo/demo_person_pl_full_cut.gif)

*Live demo: all 65 convolution calls run on the PL @125 MHz, IR camera 256×192 → 320×320, a pedestrian
walking through is detected throughout (conf 0.6–0.9). 230 ms per frame, 4.35 FPS; the GIF plays at real speed.*

## Why

Night-time surveillance needs two things at once: **see in the dark** (thermal) and **run next to the camera**.
Streaming video to a server costs bandwidth, latency and privacy; a GPU costs power and money.
Our bet is frugal: a few-dollar SoC FPGA (Zynq-7020) where every convolution is a hardware circuit and the CPU only assists.
The payoff: **6.5× faster than the CPU software baseline with near-zero accuracy loss.**

## Results (board-measured)

| Metric | Value |
|---|---|
| Frame latency / rate | **204.6 ms / 4.89 FPS** @ 125 MHz |
| vs. CPU baseline | ARM dual-core fp32 ncnn: 1340 ms → **≈6.5× speed-up** |
| Detection accuracy (INT8) | mAP50 **0.4746** vs. fp32 0.4750 |
| Numerical correctness | all 64 conv layers **bit-exact** against the bit-accurate simulator; board output gate PASS |
| Utilization | DSP 169/220 (76.8%) · BRAM 83/140 (59.3%) · LUT 37.7K/53.2K (70.9%) |
| Timing | WNS **+0.118 ns**, timing closed |

*mAP on a 300-image M3FD infrared evaluation subset; frame time is the 10-image whole-network board test average.*

## How it is partitioned

```
 IR frame ──letterbox + INT8 quant (ARM NEON)──┐
                                               ▼
                               ┌──────────── Zynq-7020 ───────────┐
                               │ PL (FPGA logic)                  │
                               │  65 conv calls, all INT8 in HW:  │
                               │  64-lane MAC grid, II=1 pipeline │
                               │  3×3 line buffers, per-channel    │
                               │  requant, SiLU lookup             │
                               ├──────────────────────────────────┤
                               │ PS (dual Cortex-A9)              │
                               │  add/concat/maxpool/resize glue  │
                               │  (hand-tuned NEON) + DFL decode  │
                               └──────────────────────────────────┘
                                               ▼ TCP
                       PC viewer: boxes · latency panel · export
```

In one sentence: **the FPGA does the heavy lifting (all convolutions), the ARM does the light work (glue operators and decoding), joined by exact int32 partial sums.**

## Hardware and toolchain

- **Device**: Zynq-7020 (xc7z020) — dual ARM Cortex-A9 + FPGA fabric, 220 DSP48E1, ~0.6 MB BRAM
- **Tools**: Vivado / Vitis HLS 2020.2; the accelerator is generated from HLS C++
- **Deployment**: Linux on the PS, registers via UIO, weights and activations streamed from DDR over HP ports; bitstream loaded via PCAP

## Technical highlights

1. **Hand-rolled PTQ**: per-channel symmetric weights + asymmetric activations, SiLU negative half handled by a precision-preserving lookup — INT8 costs only 0.04 mAP.
2. **Never trust your own simulator**: an independent ONNX Runtime `MatMulInteger` judge verifies 10.66M accumulators with zero mismatch; the requant circuit is exhaustively checked against a reference on 110M samples.
3. **Model before RTL**: a zero-fit cycle model predicts per-layer time before touching the hardware (predicted 359.8 ms vs. measured 361.2 ms, −0.4%).
4. **One DSP, two MACs**: two INT8 multiplies packed into one DSP48E1, halving the MAC budget.
5. **Finding the real bottleneck**: ARM glue was bound by per-lane `VDIV`, not memory; a Dekker split reciprocal made glue 20% faster with bit-identical output.

## What we did not achieve (honest list)

- 4.89 FPS is still far from 25 FPS real time. The remaining big item is ARM glue (moving glue operators onto the PL is the next step, see `docs/next_round_optimizations.md`).
- A 128-lane design was abandoned for insufficient timing margin; 64 lanes it is.
- 3 MB of weights do not fit 0.6 MB of on-chip BRAM (physics), so they stream from DDR — memory is still an optimization axis.
- mAP is measured on a 300-image subset, not the full test set.

## Run it yourself

```bash
# 1. Quantization export (layer table + hardware params)
python scripts/pl_quant_export.py

# 2. HLS engine: C simulation + synthesis (bit-exact check on 65 layers)
vitis_hls -f accel/run_engine.tcl

# 3. Bitstream (synth + impl + write_bitstream, with built-in utilization/timing gates)
vivado -mode batch -source deploy/pl/build_engine.tcl

# 4. Deploy to the board and run the whole-network board test
bash deploy/pl/engine_deploy.sh

# 5. PC viewer (optional): image list → board inference → annotated export
python host/app.py --host <board-ip> --port 5000 --dir data/xxx
```

## Repository layout

| Path | Contents |
|---|---|
| `accel/` | HLS engine: `conv_engine.cpp` (64-lane × KP dual-MAC grid, line buffers, requant), `pl_requant.h`, bit-exact testbenches |
| `scripts/` | PTQ export, bit-accurate simulator, independent judges, cycle model, board comparison |
| `deploy/pl/` | Vivado build with gates, implementation diagnostics, board bring-up / PCAP load |
| `deploy/zynq/` | Board app: `ir_infer.cpp`, `pl_full.cpp` (orchestration + NEON glue + DFL tail), cross-compile notes |
| `host/` | PC viewer (`live_view.py`), batch annotator (`app.py`), protocol |
| `export/`, `train/`, `docs/` | export scripts, training recipes, full report / metrics / demo |

## Contributing, license, citation

Contributions (performance/area, instruments, docs, ports) are welcome — see [CONTRIBUTING.md](CONTRIBUTING.md) and [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).
Released under the [MIT License](LICENSE). Model weights, ONNX and quantized parameter binaries are not redistributed; rebuild them with `scripts/pl_quant_export.py`.
Use "Cite this repository" on the right (`CITATION.cff`).
