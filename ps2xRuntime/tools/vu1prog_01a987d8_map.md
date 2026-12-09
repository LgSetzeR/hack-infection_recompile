# VU1 program vu1prog_01a987d85c2055b4 (.hack field renderer) — map

Disassembly: `python -I ps2xRuntime/tools/vu1dis.py ps2xRuntime/src/runner/vu1/vu1prog_01a987d85c2055b4.cpp`
(the table of the 31 MSCAL/MSCNT entries is `kEntries` in that file).

First reading, 2026-12-08. Addresses are byte addresses in micro memory; qword addresses (vi) in VU1 data memory.

| Entry | What it is | Notes |
|---|---|---|
| 0000 | Setup: loads the view matrix (vf1-vf4 from qw 8-11), the light matrix (vf9-vf12, qw 12-15), light directions vf5-vf7 (qw 16-18, normalised with ERSQRT), vf13/vf14 (clip box), vf15 (fog: z/w params), vf30/vf31 | Called once per scene/camera change |
| 0110 | Per object: vf16 = qw 8 (vf16.z = address of the vertex routine, vf16.y = mode), vf17.y | Sets the state the next batch reads: why batches cannot start before it ends |
| 0130 / 0170 | Batch, unlit: XTOP buffer, qw 0 = GIF tag (NLOOP = vertex count), output at buffer+0xC9, then JR vf16.z | 0130 = first batch of an object (resets vi7/vi8, takes vf18.y from vf17) |
| 0a08 / 0a40 | Same dispatcher for the lit path | |
| 0318, 0428, 0590, 07f0, 0c08 ... | Vertex loops picked by vf16.z: pos (ITOF12) x view matrix, Q = 1/w, fog in vf18.w (MAX/MINI clamp), FTOI4 xyz, ST (ITOF12 x Q), colour (ITOF0), ADC bit in w; 0428/0590 also compute clip flags (FMAND with vf13/vf14) | 4 qwords out per vertex, XGKICK at the end |
| 0da0 / 0ef0 | Clipping of triangles that cross the clip box (state saved at qw 129-132) | |
| 1fb0 | Subroutine (BAL vi15): multiplies a bone matrix (qw at vi1) by the view matrix into vf1-vf4 | |
| 1960, 1a40, 1e20, 2610, 2b40 | Skinned / lit vertex loops (normals x light dirs vf5-vf7, light colours vf9-vf12, ERLENG) | |
| 20c8 / 2078 | Setup of the skinned/lit path (matrices from qw 0-3, 8-10, 12-19) | |
| 2198, 26f0, 27d0 | Skinned batches (characters): headers at XTOP, BAL 1fb0 per bone | 26f0/2198 fail the parallel runs most in Mac Anu |
| 2ca8, 2e90, 2f20 | Other effects: constants from qw 393-404, 0x212 tables | |
| 2f78, 3208, 3310 | Strips built from point pairs (trails / lines), output at buffer+0x49 | |
| 3710 | Screen-space triangle (3 x DIV, cross product) | |

Why the parallel VU1 runs fail here: every batch reads registers that small MSCALs before it set
(0000, 0110, 20c8: matrices, vf16 routine address and mode), and vertex loops keep vi7/vi8 between batches.
