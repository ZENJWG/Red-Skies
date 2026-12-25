#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace input {
struct Pad;
}

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
inline constexpr uint32_t kFpsCapRefresh = 1;  // fps_cap: the monitor's refresh rate

struct Settings {
    DisplayMode display_mode = DisplayMode::Borderless;
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    uint32_t render_percent = 75;    // of the output height
    uint32_t fps_cap = 0;             // 0 unlimited, kFpsCapRefresh the monitor's refresh rate
    bool vsync = true;
    uint32_t interface_animations = 2;  // off, reduced, full
    uint32_t aniso = 16;              // 0 as the game asks
    bool original_aspect = false;    // 4:3 with bars at the sides on any output, the console told of a 4:3 TV
    uint32_t hud_scale = 80;        // the HUD's size in percent (50-200), each element in its own shape: corner and edge
                                     // elements grow from their corner or edge, the rest about their own centre
    uint32_t overlay_scale = 75;    // the FPS counter's and the notes' size in percent (50-300)
    uint32_t screenshot_key = 0x72;  // the key that saves a screenshot, a Windows virtual key (F3); F12 always does too
    uint32_t vanilla_key = 0x2E;     // the key that switches between the vanilla visuals and Red Skies' (Delete)
    // HDR output's screenshots: 0 an SDR PNG (the game's own SDR picture) and an HDR PNG (16 bits, Rec. 2020 and PQ
    // marked by its cICP chunk: the picture as the screen shows it), 1 the HDR PNG only, 2 the SDR PNG only. Without HDR
    // the SDR PNG
    uint32_t screenshot_hdr = 0;
    // the HDR picture's file: 0 both an HDR PNG (cICP: Chrome, Edge) and a JPEG XR (.jxr, lossless scRGB: Windows Photos,
    // the Xbox Game Bar's format), 1 the PNG only, 2 the JPEG XR only
    uint32_t screenshot_hdr_format = 0;
    bool modern_target_markers = true;  // HD 2D: markers and HUD sprites drawn by shaders, the rest of the HUD and menus by hudSharp
    bool hud_texture_override = false;  // a texture pack's HUD images replace HD 2D's drawings
    bool fit_hud = true;             // wider than 4:3: 2D (HUD, menus) keeps its shape and 4:3 layout, centered
    bool upscale_videos = true;      // video frames and stills: bicubic and deinterlaced instead of bilinear
    uint32_t dump_video_format = 0;  // the launcher's dump writes the cutscenes as 0 their Bink files as they are, 1 MP4 (lossless)
    uint32_t dump_video_codec = 1;   // the launcher's dump writes the cutscenes as 0 H.264, 1 HEVC (H.265), 2 AV1
    bool replace_movies = true;      // movies\replacement\<movie>.mp4 beside the exe played in place of the movie (gpu/movies.h)
    bool skip_intro = true;          // the game's intro movies (GameInfo::intro_movies) are not played at startup
    bool mesh_gpu_cache = true;
    bool rt_reuse_scene = true;
    uint32_t rt_light_divisor = 2;
    uint32_t cloud_divisor = 2;
    uint32_t mist_samples = 32;
    uint32_t ocean_hz = 0;
    uint32_t coast_hz = 0;
    uint32_t post_divisor = 2;
    uint32_t effect_light_budget = 48;
    uint32_t reflection_quality = 2;
    uint32_t effects_profile = 1; // manual, balanced, performance
    bool adaptive_effects = false;
    uint32_t effects_gpu_budget = 6;
    uint32_t mesh_quality = 2;        // normal model, low/medium/high, 3 vanilla (the game's own)
    uint32_t mesh_lod_quality = 1;    // a lower preset, 3 disables distance switching
    uint32_t mesh_lod_distance = 1250;  // game units from the nearest model bound
    std::string clean_model;
    std::string upscale_model;
    bool local_materials = true;
    bool material_replacements = true;
    uint32_t material_ai = 3;          // building local materials: 0 rules only, 1 AI (PBRify, CLIP), 2 + Marigold, 3 Ultra (SigLIP 2, CLIPSeg regions)
    bool pom = false;
    bool pom_invert = false;
    uint32_t pom_depth = 2;
    uint32_t pom_steps = 16;
    uint32_t roughness_scale = 100;
    uint32_t metal_scale = 100;
    bool normal_only = false;
    bool normal_invert = false;
    uint32_t normal_radius = 1;
    bool delete_source_pngs = true;
    bool local_meshes = true, local_textures = true;
    bool custom_meshes = true;       // OBJ overrides in meshes\replacement
    bool dump_meshes = false;        // original geometry to meshes\dumps during play
    bool custom_textures = true;     // images in textures\replacement\ beside the exe replace the game's
    bool async_shaders = true;      // effects' new shaders and pipelines made on workers, the effect drawn once ready
    bool dump_textures = false;      // each texture once into textures\dumps\ beside the exe, as it is drawn
    uint32_t texture_dump_format = 0;  // 0 PNG, 1 DDS
    // dumped textures sorted by what the game draws with them, into textures\dumps\particles, hud, menus and world
    // (a texture by its first draw); the launcher's dump of the disc sorts those the game drew before, the rest into
    // unsorted. Off: all in textures\dumps
    bool texture_dump_sorted = true;
    uint32_t rt_shadow_samples = 4;  // soft shadow rays per pixel: 1, 2 or 4
    bool rt_cutout_geometry = true;  // include alpha-tested foliage/fences in the shared DXR scene
    uint32_t coast_collect_interval = 2; // collect static shore geometry every N rendered frames
    bool coastal_simulation = true; // GPU shallow-water solver; analytical breakers remain when off
    bool coastal_spray = true; // particle spray along the coast, separate from aircraft wakes
    uint32_t effects_distance = 3000; // world units for aircraft effects tracking
    uint32_t effects_segments = 48; // cap on visible vapour/spray segments
    std::string lighting_mode = "auto"; // saved preference, resolved on each device creation
    bool raster_lighting = false; // active renderer, never serialized
    bool raster_bent_normals = true;
    bool raster_ssilvb = true;
    bool raster_probes = true;
    bool raster_sky_ibl = true;
    bool raster_sssr = true;
    bool raster_planar = true;
    bool raster_hiz = true;
    bool raster_temporal = true;
    bool anisotropic_ggx = true;
    bool rt_shadows = true;           // ray traced sun shadows (DXR 1.1); F4 toggles them in game
    uint32_t rt_shadow_strength = 40;  // how much a ray traced shadow darkens, 0 to 100%
    bool rt_soft_shadows = true;       // penumbras from the sun's disc: sharp at contact, softer with distance
    uint32_t rt_shadow_sun_size = 100;   // the sun's size for the soft shadows, % of the real one's (0.53 degrees)
    uint32_t rt_shadow_bias = 100;      // the shadow rays' offset off the surface, % of the computed one
    uint32_t rt_shadow_filter = 100;    // the shadow edge filter's width, %; 0 the raw trace
    uint32_t rt_shadow_grace = 60;      // frames a caster in view the game skipped keeps its shadow
    uint32_t rt_shadow_memory = 300;     // seconds an off-screen caster keeps casting
    uint32_t rt_shadow_memory_tris = 32; // millions of triangles kept for off-screen casters
    uint32_t rt_cutout_detail = 256;    // the alpha tested casters' cut-out masks, texels across (64 to 512)
    bool rt_ao = true;                 // ray traced ambient occlusion (DXR 1.1; gpu/rt_gi.h)
    bool rt_gi = true;                 // ray traced one bounce diffuse global illumination
    uint32_t rt_ao_strength = 100;     // 0 to 300%
    uint32_t rt_gi_strength = 100;     // 0 to 300%
    bool modern_sky = true;            // physically based sky and volumetric clouds over the game's sky dome; F6
    uint32_t cloud_coverage = 65;       // modern sky: share of the sky under cloud, 0 to 100%
    uint32_t cloud_bottom = 1500;       // modern sky: cloud layer base and top, in game units (about metres)
    uint32_t cloud_top = 4000;
    uint32_t cirrus_coverage = 50;      // modern sky: the high, wispy cirrus layer, 0 to 100%
    bool sky_dome = true;               // modern sky: the level's own painted sky (the game's panorama) over it
    uint32_t sky_dome_strength = 70;     // how much of it shows, 0 to 100%
    // the camera's effects after the world, before the HUD (gpu/post_fx.h)
    bool motion_blur = false;            // the world blurred along the camera's motion (not the plane it follows)
    uint32_t motion_blur_strength = 25; // 0 to 200%
    bool bloom = true;                  // bright light glows
    uint32_t bloom_strength = 50;       // 0 to 200%
    bool lens_flare = true;             // the sun's flare and ghosts when it is in view
    bool auto_exposure = true;          // the eye adapts: darker scenes brightened, bright ones toned down a little
    bool contrails = true;              // the planes' wing trails, and wingtip condensation inside clouds
    uint32_t contrail_width = 100, contrail_density = 100, contrail_length = 100;  // of those, 0 or 25 to 400%
    uint32_t vapour_width = 100, vapour_density = 100, vapour_length = 100;        // of the wingtip vapour
    bool trail_dynamic = true;          // both thicker in clouds, mist and smoke, thinned by fire and explosions
    bool terrain_mist = true;           // mist and low cloud on the high ground, fog in the valleys (with the modern sky)
    uint32_t terrain_mist_strength = 100;  // 0 to 300%
    bool god_rays = true;               // shafts of sunlight through clouds, smoke and gaps
    uint32_t god_rays_strength = 75;    // 0 to 200%
    // particles (docs/GUIDE.md, Particles): vanilla the game's own, enhanced the Red Skies touches over them (soft
    // particles, 3D particles always, explosion debris), redskies the GPU particle system (gpu/gpu_particles.h) drawing the
    // game's smoke, fire, explosions, dust, spray, sparks and tracers itself, with sparks,
    // rain, spray, dust and tracers as the real things are (the old modern and realistic, merged)
    std::string particle_system = "redskies";
    std::string particle_quality = "ultra";     // low, medium, high, ultra, cinematic: the GPU particles' budget
    bool gpu_particles = true;                 // modern: the GPU simulated sparks, embers and smoke thrown off effects
    std::string particle_budget = "adaptive";  // fixed or adaptive (emission eased down near the budget)
    uint32_t volumetric_explosions = 4;        // 0 off to 4 ultra: fire and explosions marched as volumes
    uint32_t volumetric_smoke = 4;             // 0 off to 4 ultra: smoke and dust marched as volumes
    bool particle_lighting = true;             // sun, sky and the effects' own lights on particles
    uint32_t particle_shadows = 3;             // 0 off to 4 ultra: smoke shading itself away from the sun
    bool heat_distortion = true;               // air shimmering over fire and explosions
    // off; depth: GPU particles bounce off what is on screen; world: off the ray traced scene (off screen too; needs
    // ray tracing, else depth); hybrid: depth where the screen shows what is ahead, the world elsewhere
    std::string particle_collision = "hybrid";
    bool particle_turbulence = true;           // aircraft wakes stir GPU particles
    bool cloud_wisps = true;                   // the game's cloud puffs round the plane as GPU cloud wisps
    uint32_t cloud_wisp_streaks = 25;         // their streak's length along the plane's flight past them, 0 (round) to 300%
    uint32_t cloud_wisp_width = 50;           // their streak's width, 25 to 200%
    uint32_t cloud_wisp_amount = 25;          // how many: a multiplier, 0 to 400%
    bool cloud_wisp_dynamic = true;            // more when fast or boosting and inside clouds, mist or smoke
    bool tracer_smoke = true;                  // tracers leave a thin wavering trail of smoke (GPU particles)
    uint32_t tracer_smoke_amount = 25;        // how thick the trail is: puffs along it, 0 to 300%
    uint32_t tracer_smoke_width = 25;         // how wide its puffs are, 25 to 300%
    bool particle_environment = true;          // wind, gusts and blasts push GPU particles
    // off, selective (the few nearest blasts and fires, half the bricks) or full (default): simulated fire and smoke
    std::string fluid_simulation = "full";
    // what solves it: native (default: gpu/sparse_fluid.h, on the renderer's own device) or flow (NVIDIA Flow in local
    // boxes, gpu/flow_fluid.h, on a Vulkan device beside it, a frame or two behind; native without its DLLs)
    std::string fluid_solver = "native";
    // before (default): with a temporal upscaler, smoke, dust, mist, fire volumes, the heat haze and the fluid grids are
    // drawn before it (accumulated by it over frames, with a reactive mask so they do not smear), sparks, tracers and
    // flashes after it, sharp; after: every modern particle after the upscale, as before
    std::string particle_upscale = "before";
    bool particle_temporal = true;             // the volumes' noise accumulated over frames (jittered, reprojected)
    bool air_field = true;                     // the shared air: propeller wash and blasts' air move the effects
    bool async_particles = true;              // the GPU particles simulated on a compute queue, beside the next frame's world
    bool physx_debris = true;                  // Red Skies particles: the game's thrown wreck pieces as PhysX rigid bodies
    bool blast_wreckage = true;                // Red Skies particles: wreckage panels at large explosions, broken by Blast
    bool particle_diagnostics = true;         // particle counts in the log every few seconds
    uint32_t particle_draw_distance = 5000;    // modern: GPU particles drawn out to this distance (250 to 8000 units)
    bool smoke_lighting = true;         // smoke and dust shaded by the sun: lit edges, darker cores, glowing against it
    bool surface_detail = true;         // relief from the textures themselves, lit from the sun's side
    uint32_t surface_detail_strength = 50;  // 0 to 200%
    // material maps (PBR): a texture pack's <name>_rs images (normal, roughness, metallic) light the textures they
    // are made for: their bumps by the sun and sky, the sun's highlight on smooth and metal parts, metal's reflection
    bool material_maps = true;
    uint32_t material_bumps = 100;      // the maps' normals, 0 to 200%
    uint32_t material_shine = 100;      // the sun's highlight and the reflections, 0 to 200%
    uint32_t material_gloss = 100;      // smooth surfaces' own highlight and reflection, 0 to 200%
    std::string film_look = "off";      // colour grading: "off", "technicolor", "newsreel", "noir", "vivid"
    uint32_t film_grain = 0;            // 0 to 100%
    uint32_t vignette = 0;              // darker corners, 0 to 100%
    bool region_grade = true;           // a colour grade for each region (Sea Haven, Arixo, Chicago, the Lost City)
    uint32_t region_grade_strength = 70;  // 0 to 100%
    uint32_t lens_softness = 0;         // the picture's edges soft, as an old lens, 0 to 100%
    bool shockwaves = true;             // explosions send a ring of bent light out (with the effect lights)
    bool explosion_debris = true;       // sparks, embers and lingering smoke from explosions and fires (gpu/debris.h)
    bool debris_physics = true;
    bool cpu_profile = false;  // core/sampler.h: a sampling profiler, its findings in the log every 15 s
    bool diagnostics = true;  // logs\*.log and the renderer's timing diagnostics; off writes no logs and skips the timers
    uint32_t debris_lifetime = 7;      // multiplier for newly spawned fragments, casings and extra effects
    uint32_t debris_amount = 100;       // how many of them, 25 to 200%
    uint32_t light_halos = 100;         // lamps and fires glow through fog and haze, strongest at night, 0 to 200%
    bool glossy_planes = true;          // shiny surfaces reflect more at grazing angles (with ray traced reflections)
    bool water_caustics = true;         // modern water: rippling light on the seabed in the shallows, a sharper sun glitter
    // the vegetation (gpu/vegetation.h). Its preset: custom, performance, balanced, high, ultra: a preset sets the
    // values below it (VegetationPreset), one of them changed by hand makes it custom
    std::string vegetation_quality = "custom";
    bool ground_cover = true;        // grass, moss and other plants on the terrain
    bool grass_blades = true;       // with ground_cover: blades of grass and the other plants (gpu/vegetation.h)
    uint32_t grass_height = 600;     // their height in percent (25-1500; 100 is about 0.5 to 1.1 m)
    uint32_t grass_density = 150;    // in percent (25-800; 100 is about 60 blades a square metre)
    uint32_t grass_distance = 500;   // the farthest blade, metres (40-10000); the ground carries its colour on past it
    uint32_t grass_width = 100;      // blade thickness in percent (25-1000)
    bool moss_blades = true;         // with ground_cover: moss and lichen on rock and damp ground, drawn as moss_mode says
    uint32_t moss_height = 150;      // in percent (25-1500; 100 is about 4 to 10 cm)
    uint32_t moss_density = 100;     // in percent (25-800)
    uint32_t moss_distance = 5000;     // the farthest cushion with a shape of its own, metres (10-10000); the material past it
    uint32_t moss_width = 100;       // leaf thickness in percent (25-1000)
    std::string moss_mode = "leaves";  // material (the rock's surface alone), hybrid (cushions of shells and leaves close by), leaves (twice as far)
    bool grass_species = true;       // several species by the ground they stand on; off, one grass
    std::string vegetation_flowers = "high";  // wildflowers, ferns, clover, reeds, shrubs and ivy: off, sparse, medium, high
    std::string grass_transmission = "on";    // sunlight through the blades: off, approximate, on
    bool grass_propwash = true;      // the aircraft's wash and slipstream push it
    bool grass_blast = true;         // explosions push it in a ring
    bool vegetation_damage = true;   // flattened by crashes, scorched by fires and blasts, growing back slowly
    std::string vegetation_shadows = "detailed";  // its own shade: analytical (at the roots), cached (the canopy's), detailed (the clumps' too)
    std::string grass_detail = "detailed";      // the blades' curve: simple, medium, detailed
    uint32_t vegetation_wind_rate = 30;         // steps a second of the bending, 15 to 60
    float vegetation_budget = 3.0f;  // the GPU time it keeps to by drawing fewer blades, ms (0: never fewer)
    std::string vegetation_season = "summer";   // summer, spring, autumn, winter
    std::string vegetation_backend = "auto";    // auto and mesh: compute culling and indirect mesh dispatch; work_graph: D3D12 Work Graphs where the GPU has them
    uint32_t foliage_sway = 100;        // trees and bushes sway in the wind, 0 to 200%
    // the wind (gpu/wind.h) everything moves in: grass, moss, trees, the sea's foam, smoke, particles and clouds
    uint32_t wind_strength = 25;       // its speed, 0 to 200%
    uint32_t wind_variation = 150;      // how far its direction swings over time and swirls across the ground, 0 to 200%
    uint32_t wind_gusts = 50;          // how strong and how often gusts sweep through, each from its own direction, 0 to 200%
    uint32_t grass_coverage = 100;      // how fully grass and moss fill the ground the terrain marks as grassy, 50 to 300%
    bool air_asset_wakes = true;       // detect elevated rigid moving assets not in the unit list
    uint32_t air_wake_budget = 8;      // local atmospheric wake capsules, 4 to 12
    uint32_t effect_wake = 50;         // smoke, fire and explosions stirred by the planes flying through, 0 to 200%
    bool vapour_trails = true;          // wingtip vapour inside smoke and visible terrain mist
    uint32_t light_shafts = 100;        // sunlight in shafts through the haze below the clouds, 0 to 200%
    bool depth_of_field = false;         // close-ups (the hangar, cutscenes): the background softly out of focus
    std::string rain = "auto";          // "auto" (stormy, overcast skies), "on", "off": wet surfaces and falling rain
    bool exhaust_haze = true;           // heat shimmer behind the planes' engines
    bool soft_particles = true;         // blended effects fade where they meet a surface instead of cutting a hard line
    uint32_t soft_particle_depth = 100; // how deep each soft particle is taken to be, 25 to 400%
    bool effect_lights = true;          // the game's fire, explosions, tracers and flashes light the world around them
    uint32_t effect_light_strength = 100;  // their light, 0 to 300%
    bool subtitles = true;              // subtitles from subtitles\subtitles_<lang>.txt (gpu/subtitles.h)
    std::string subtitles_language = "en";    // "auto": the dialogue's language; "en", "de", "fr"
    bool subtitles_positional = true;   // lines at their source in the world, or on the screen's edge toward it
    bool subtitle_speaker_names = true; // the speaker's name over the line
    bool closed_captions = false;      // captions for sounds that are not lines or music ([explosion]...)
    bool music_captions = false;        // a caption as a music track starts ([Intense battle music])
    bool ui_captions = false;           // captions for the menus' own sounds ([menu selection]); with closed_captions
    uint32_t subtitle_size = 100;       // 50 to 300%
    uint32_t subtitle_background = 10;  // the box behind a line, 0 (none) to 100% opaque
    bool modern_boost = true;           // the boost's heat haze and speed blur at full resolution in place of the game's
                                        // 256x256 shimmer (gpu/spray.h kBoostHlsl)
    bool lens_water = true;             // modern water on the lens in place of the game's droplets (gpu/spray.h)
    bool water_spray = true;            // spray and wakes from planes and boats low over the sea
    uint32_t aircraft_water_wake = 75; // flyby surface disturbance, 0 to 200%
    uint32_t aircraft_wake_height = 30; // maximum height above sea in game units
    uint32_t aircraft_wake_budget = 16; // surface trail segments, within shared budget
    uint32_t spray_strength = 100;      // 0 to 400%: how much and how high the sea sprays up under low planes
    uint32_t lens_water_density = 150;  // 0 to 300%: how many drops gather and run on the lens
    std::string weather = "auto";       // "auto": each level's own sky sets the modern sky's colours, its cloud cover and
                                        // the sea's wind (around cloud_coverage and water_wind); "fixed": the settings
    bool cloud_shadows = true;          // modern sky's clouds shadow the world (in the ray traced shadow pass)
    std::string hdr = "auto";           // HDR10 output: "auto" while Windows HDR is on for the game's display, "off"
    uint32_t hdr_paper_white = 300;     // HDR: base white and overlay brightness in nits
    uint32_t hdr_peak = 0;              // HDR: highlight ceiling in nits at 100%; 0: display peak
    uint32_t hdr_highlights = 60;       // HDR: how far the brightest parts reach past paper white, 0 to 100%
    bool fast_clouds = true;            // modern sky: half the sky's pixels traced each frame, the rest from the last
    bool modern_fog = true;             // with the modern sky: aerial perspective height fog in place of the game's fog
    uint32_t fog_distance = 10000;          // modern fog: how far (game units) until the world is nearly gone; 0: the game's
                                        // (times draw_distance)
    uint32_t horizon_haze = 50;         // modern fog: how far up the sky the haze reaches over the horizon, 0 (none) to
                                        // 100%; the sky at the horizon is the fog's, so the far sea's edge never shows
    uint32_t draw_distance = 500;       // the game's draw distance (its camera's far value), 100 (original) to 500%;
                                        // its fog reaches as far (src/common/draw_distance.cpp)
    bool rt_reflections = true;         // ray traced reflections on the modern water and in place of the game's env maps (DXR 1.1)
    bool modern_water = true;          // a simulated (FFT) ocean in place of the game's sea; F11
    uint32_t water_wind = 9;            // modern water: wind speed in m/s, 1 to 30 (sets the waves' size)
    uint32_t water_choppiness = 100;    // modern water: how sharp the crests are, 0 to 200%
    uint32_t water_foam = 50;           // modern water: whitecaps and shore foam, 0 to 100%
    // temporal upscaling of the 3D world, the HUD drawn after it at the output's size (gpu/upscaler.h): "auto" picks
    // the GPU maker's own (NVIDIA DLSS, AMD FSR, Intel XeSS), or "dlss", "fsr", "xess", "off" (render_percent then)
    std::string upscaler = "auto";
    std::string upscaler_quality = "quality";   // "native" (DLAA / native AA), "quality", "balanced", "performance",
                                               // "ultra_performance"
    uint32_t upscaler_sharpness = 10;          // AMD RCAS, 0 (off) to 100%: FSR's own, else a pass on the presented frame
    // "auto" (2x), "2x" through "6x": the GPU maker's frame generation where it runs (needs an upscaler; read at start)
    std::string frame_generation = "auto";
    // whose: "auto" DLSS-G when available on NVIDIA, XeSS-FG on Intel, else FSR; or "dlss", "fsr", "xess"
    std::string frame_generator = "auto";
    // frame pacing and latency (the Frame pacing page)
    std::string low_latency = "on";      // off, on, boost: NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL (gpu/low_latency.h)
    std::string frame_limiter = "auto";  // auto: the low latency driver holds the fps cap when it runs; precise: Pace's timer
    bool vrr_cap = true;                 // with VSync, cap at refresh - refresh^2/3600 (G-SYNC / FreeSync displays)
    uint32_t max_frame_latency = 2;      // frames the CPU may queue (1-3), waitable swap chain without a proxy swap chain
    bool timer_resolution = true;        // the finest Windows timer (0.5 ms) and no power throttling (EcoQoS)
    bool mmcss = true;                   // the game's and the renderer's threads in MMCSS's "Games" task
    bool high_priority = true;           // above normal CPU priority, a high priority GPU queue (read at start)
    std::string shader_compiler = "auto";  // "auto": DXC (Shader Model 6) where it and the GPU can; "fxc": SM 5.0
    uint32_t language = 1;             // the console's language (XC_LANGUAGE): 1 English, 2 Japanese, 3 German,
                                       // 4 French, 5 Spanish, 6 Italian, 7 Korean, 8 Chinese (traditional)
    uint32_t audio_output = 0;         // audio::kOutputAuto, Stereo, Surround or Mono
    std::string join_ip;                   // co-op: a host past the LAN the system link search also asks
    std::string game_path;                 // the game: a disc image (.iso) or a folder with the xbe; empty: assets
    std::string accepted_release;          // SHA-1 of another release's xbe the player chose to start: not asked again
};

Settings& Get();
// the particle system in use (Settings::particle_system)
// the particle viewer's choice while it is open, over the setting (which it leaves as it is): 0 none, 1 Red Skies,
// 2 enhanced (the viewer draws the game's sprites the enhanced system's way itself; the GPU particle engine runs under
// every choice, for the viewer's sprites)
inline std::atomic<int> g_particles_view{0};
inline bool ParticlesVanilla() { return !g_particles_view.load(std::memory_order_relaxed) && Get().particle_system == "vanilla"; }
inline bool ParticlesEnhanced() { return !g_particles_view.load(std::memory_order_relaxed) && Get().particle_system == "enhanced"; }
// the GPU particle engine (the Red Skies particle system, gpu/gpu_particles.h)
inline bool ParticlesModern() {
    return g_particles_view.load(std::memory_order_relaxed) || Get().particle_system == "redskies";
}
void Load();
void Save();
// the vegetation's preset put into its settings (custom: nothing), and which preset they are now
void ApplyVegetationPreset(Settings& s, const std::string& name);
std::string VegetationPreset(const Settings& s);

// vanilla visuals: every Red Skies visual setting at the original game's value (VanillaPreset), the player's own kept
// aside and put back on the way out; the settings file always keeps the player's own. Not kept across runs
bool VanillaVisuals();
void RequestVanillaToggle();  // any thread: switched by the renderer at the start of its next frame
bool TakeVanillaToggle();     // the renderer: a switch was asked for since the last call
void SetVanillaVisuals(bool on);
// every setting and GameInfo option back to its default but the game's path, the accepted release and the options
// named in keep; what GameInfo::load reads (key bindings) stays. The caller saves
void ResetToDefaults(const std::vector<std::string>& keep);
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();
Mode CachedOutput();  // Output, looked up again only when the resolution setting or the window's monitor changes
float RenderScale(uint32_t guest_height);
// the window is 3:2 or wider: the console reports a widescreen TV (original_aspect off)
bool Widescreen();
// the shape the frame is shown in: the window's own (portrait, 16:10, 16:9, 21:9, 32:9, anything), so the view widened
// or heightened to match fills it with nothing stretched and no bars; 4:3 with original_aspect
float PresentAspect();

std::filesystem::path ExeDir();
// the game in assets (game_files.cpp): its folder and this executable's xbe, from the extracted files or a disc
// image (.iso), which it mounts as D:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xbe;
};
bool FindGame(GameFiles& game);
// what a disc image or game folder holds, for a launcher to show before the game starts
enum class GameProbe { Missing, Match, OtherRelease };
GameProbe ProbeGame(const std::filesystem::path& path);
std::filesystem::path DefaultGamePath();  // the assets folder beside the exe or above it, empty without one
std::string Sha1(const std::vector<uint8_t>& data);  // lower case hex
// the recompiled code, <exe>.dll, built from the game in assets when missing or out of date (game_code.cpp) and
// loaded; false after telling the player why the game cannot start, or when they chose not to start it yet
bool PrepareGameCode(const GameFiles& game);
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
void* Window();  // HWND
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// relaunched: the previous instance keeps its window up until this one has shown its first frames (handover.cpp)
bool StartHandover();   // window thread, at launch; true: the game window starts hidden
bool HandingOver();
void FinishHandover();  // any thread but the window thread's: opens the game window, lets the old instance go

// a short line for the player at the bottom of the screen, which the game's ui draws for a few seconds; a note posted
// with relaunch set waits for the next instance (a title relaunch), handed over in the environment
void PostNote(const std::string& text, bool relaunch = false);
std::string TakeNote();  // a note posted since the last call, once; empty without one

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();

// what the game repo defines once
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // xbe file name, SHA-1: other releases the executable runs, each from its own [xbe] named config
    std::vector<std::pair<const char*, const char*>> releases;
    const char* version = nullptr;  // the release, in the log's first line
    // the movies the game plays before its start menu, by file name without folder or extension (lower case): with
    // skip_intro each is skipped the first time it opens, as if its file were missing
    std::vector<const char*> intro_movies;
};
extern const GameInfo kGame;

// sleeps out the rest of the frame for the fps cap
void Pace();
// frame generation's frames made between two rendered ones (0: off), set by the renderer each frame: Pace then caps
// the rendered frames at 95% of the display's refresh over the frames shown for each, so the generated ones never
// outrun the display and queue up (input lag, uneven motion)
void SetGeneratedFrames(uint32_t n);
// the low latency driver holds that cap itself (Reflex's, Anti-Lag 2's or XeLL's frame limiter at the frame's start):
// Pace then leaves it alone, as two pacers on two threads made the frames' times on screen drift from the times the
// game moved by (uneven motion)
void SetDriverLimits(bool on);
// the calling thread into MMCSS's "Games" task (or out again) as the mmcss setting says; cheap when nothing changed
void BoostThread();
// the Frame pacing page's status line, set by the renderer
void SetLatencyStatus(const std::string& s);
std::string LatencyStatus();
// the game window's monitor's refresh rate (0 unreadable), and the rendered frame rate Pace holds to (0 none): the
// fps cap, or with frame generation 95% of the refresh over the frames shown for each rendered one
uint32_t DisplayRefresh();
uint32_t PacedFps();
// hardware ray tracing as the renderer runs it, for the menu: "On, DXR 1.2: shadows, ... - 2.1 ms" or why it is
// unavailable; empty before the renderer starts
void SetRtStatus(const std::string& s);
std::string RtStatus();

}  // namespace app
