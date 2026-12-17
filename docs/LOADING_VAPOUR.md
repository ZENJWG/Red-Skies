# Loading-screen textures and local vapour (1.23.0)

## Texture replacements

The normal pack loader previously deferred every new texture to a worker, then allowed only 16 MiB / 3 ms of upload work per frame. A loading picture that is drawn once before blocking guest work can therefore retain the original even with a valid replacement. Known screen hashes and large non-linear screen pictures now use first-draw decode and upload. Normal world textures retain their asynchronous budget. This does not alter the level-zero hash scheme, replace files on disk, or intercept video playback. A first-use decode may add some loading-screen latency; large PNGs may be slower than DDS.

Place PNG or supported DDS files under `textures/replacement/` beside RedSkies.exe, with their original 16-hex-digit texture key retained. The screenshot's eight 512x512 DXT1 keys are recognized independently of render state. A valid matching DDS takes precedence over PNG as before. If an old DDS is present, remove it if the edited PNG should be used.

Look for `texture pack: screen image <key> ready before draw (<w>x<h>)` in crimsonskies.log. `no usable loading image` means a missing/failed matching replacement; keep the original rather than breaking the screen. If the runtime texture uses a different key than the disc dump, capture a fresh runtime dump and match that key. The screenshot alone cannot establish the actual runtime hash, draw count or texture path. The new priority path fixes the identified async failure mode, not every possible source of missing textures.

## Wingtip condensation

Contrails enable condensation in sufficiently dense volumetric clouds. Wingtip vapour additionally enables visible terrain mist and local smoke. No weather-wide or altitude-only trigger, including over open sea. Sea spray, aircraft-induced surface wakes, and the water mesh are independent and unchanged. The terrain-mist query now uses the shader's land/height, wind/noise, and field-edge logic instead of a broad dampness estimate. Cloud density is still a coarse CPU sample, rather than the exact fine detail of the rendered cloud. Smoke is a conservative alpha-blended sprite proxy, not verified guest emitter identity; some smoke may be missed, and other qualifying sprites can still be mistaken for smoke. The prior broader smoke proxy remains available to air-wake priority.

New deposits require local density, speed and a modest aircraft size. Stronger turns increase opacity; emission stops on exit, tubes have a lifetime of 0.75 seconds and radius approximately 0.13–0.68 units. The existing effects segment budget remains in force. No new full-screen passes or simulation textures.

## Validation

Run `g++ -std=c++20 -O2 -I sdk/runtime tools/loading_vapour_validation/test.cpp sdk/runtime/gpu/post_fx.cpp -o /tmp/rs_test && /tmp/rs_test` on a C++20 host. This tests actual portable trail code and loading priority predicates, not WIC, D3D12 or rendered pictures. Windows build, PNG/DDS first-draw load and in-game appearance must be tested with the real assets. Test clear air, cloud entry/exit, low sea flight, smoke encounters, a fog bank and a loading screen with a visibly edited replacement.
