# apu_denormals

The HRTF filter glides its coefficients to their targets by 1 % a sample. One
whose target is 0 shrinks into the denormals (below about 1.2e-38) and stops at
about 7e-44, never at 0, so the filter computes with denormals until it gets
new targets. An Intel core does that many times slower (reported for Conker:
Live & Reloaded: 0.54 to 13.94 us for one voice and frame on a Core Ultra 7
155H; an AMD Ryzen showed no difference).

The APU's frame thread therefore runs with flush-to-zero and denormals-are-zero
(`apu_fp_begin`), except while it calls the title's interrupt routine
(`apu_fp_end`). `RECOMP_APU_FTZ=0` turns that off in a title.

The test runs one voice through the real filter for 2 s both ways: the old mode
must show the denormals (the negative control), the new one none, the 16-bit
samples must be the same, and the old mode must be back afterwards. The times it
prints are for reading only: they differ on Intel, not on AMD.
