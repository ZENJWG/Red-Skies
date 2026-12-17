# Aircraft flyby water wakes

The existing spray tracker requires near-contact for its foam. This separate surface effect uses the mission-unit IDs and positions from `g_craft_source`, tracks horizontal motion and emits persistent short world-space segments. It is independent of airborne spray, coastal spray and the shallow-water solver. The existing shoreline contact rejection is unchanged.

| Setting | Default | Range |
| --- | --- | --- |
| Water & effects: Aircraft water wakes | 100% | Off to 200% |
| Water & effects: Flyby wake altitude | 25 | 5–40 game units above sea |
| Performance: Aircraft wake budget | 12 | 4–16 segments |

Requires Modern water. The Foam slider still controls all visible foam; water displacement and ripples can remain visible with foam at zero. Aircraft effects distance limits tracked craft. The global Vapour and spray budget caps combined surface wakes at 24; at least two slots are reserved when legacy wakes are present (unless fewer are available). The new effects do not require the optional coastal solver.

The position tracker accepts nearby small, low airborne units at aircraft-like speeds, rejects oversized units and implausible jumps, and fades strength with height. The unit list is not a verified plane-only actor classification; slow blimps are excluded by speed and large craft by size. Unknown sizes require a higher speed. Water-contact boat wakes and low-altitude spray still use the prior geometry-based system; overlapping segments are suppressed where practical. Disabling the new setting clears its trail history on the next water draw. Trails age out over three seconds; low segment budgets or distant craft may shorten their visible length.

The shader adds analytic, expanding surface wave packets in the existing ocean vertex shader near the camera and a matching slope/ripple and twin-streak foam profile in the pixel shader. Each segment has bounded spatial support, with cheap early bounds rejection and attenuation on dry terrain. Aircraft foam feeds the existing procedural foam shading; overlapping flyby foam uses a maximum rather than an unbounded sum. No new GPU targets, dispatches or ray tracing passes. These are visual approximations, not a fluid-dynamics or aerodynamic solver, and do not feed forces into the coastal simulation or game physics. The moving surface has no independent motion-vector field.

## Validation

Portable tests: `clang++ -std=c++20 -Wall -Wextra -Werror -I sdk/runtime tools/flyby_validation/test.cpp -o flyby_test` then run `flyby_test`. Tests cover multiple craft, height attenuation, slow/large units, boats, strength off, budgets, teleport rejection, trail decay and clock reset. The prior effects tests also pass. Windows DXC shader compilation, rendering and FPS are not measured here. For in-game testing, fly low along open water at speed; compare 0% and 150% at height 25, then increase altitude and observe the fading wake. Check AI flybys, boats and blimps. The log reports `aircraft water wakes: N flyby segments, M other wake segments` periodically; a zero count can indicate no eligible nearby mission unit or a failed classification. If needed compare budget 4/8/12 in the same scene.
