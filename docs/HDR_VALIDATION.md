# HDR regression checks (1.23.0)

## Portable checks

From the repository root:

```sh
c++ -std=c++20 -Wall -Wextra -Werror -I sdk/runtime tools/hdr_validation/test_hdr_output.cpp -o hdr-test
./hdr-test
```

The portable test exercises the calibration helper and a CPU reference for the shader's grayscale transfer. It verifies
bounds, fallback and monitor peak changes, monotonicity and control endpoints, PQ reference values, shared constants,
and white overlay behavior. It does not compile the HLSL or validate Windows swap-chain calls.

## Windows test matrix (not yet performed)

Build with `build.bat`. Use an HDR-capable display and enable **Use HDR** in Windows Display settings. Test on the same
scene, preferably with free camera paused. The standalone launcher is SDR; use Insert in-game and Advanced graphics > HDR.

| Test | Expected result |
| --- | --- |
| Windows HDR enabled, game HDR Auto | Output status shows HDR10 and effective paper/peak. F2 performance panel reports HDR. |
| Switch game HDR Off then Auto | Returns to SDR and back to HDR10 without restarting or device removal. |
| Toggle Windows HDR (Win+Alt+B where supported) | Auto follows the display after the periodic poll. |
| Paper white 100, 200, 300, 500 nits | Midtones and overlay brightness change, limited by effective peak. |
| Highlights 0, 50, 100% at fixed paper and peak | Bright game pixels change from paper white toward peak; overlay whites do not brighten. |
| Peak 400, 1000, Display at 100% Highlights | Brightest game pixels follow selected ceiling; display value uses current monitor or indicated fallback. |
| Paper 500, peak 300 | Effective paper is 300, with no highlight headroom. Settings remain saved as selected. |
| Resize, change screen mode, move between monitors | Correct HDR state/peak and no stale or incompatible RTVs. |
| DLSS-G / FSR FG / XeSS-FG, one at a time where supported | Same HDR calibration on regular and HUD-less frames; a calibration change skips interpolation then resets its history. |
| Exit and restart | All four settings are preserved. |
| Windows HDR off / unsupported | Auto remains SDR; brightness controls save but cannot change SDR output. |
| Screenshot (F3 or F12) | SDR PNG without overlays as before, plus a 16-bit Rec. 2020 PQ HDR PNG (`_hdr.png`, cICP) of the HDR output without overlays (`screenshot_hdr`). |

Look for `d3d12: HDR10 (PQ, Rec. 2020) output` and the live `HDR paper white ...` log line. Any HDR fallback or failed
color-space/resize operation should be visible in the log. Real nits depend on the display's own tone mapping, brightness,
and Windows HDR configuration; a typical SDR screenshot cannot establish HDR brightness.

This is inverse SDR tone mapping, not a conversion of the whole game's shading pipeline to scene-linear FP16.
