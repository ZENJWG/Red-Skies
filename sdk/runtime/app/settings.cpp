// the settings file beside the exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <sstream>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"

namespace app {

namespace {

const char* kModes[] = {"fullscreen", "borderless", "windowed"};

std::filesystem::path File() { return ExeDir() / kGame.settings; }

}  // namespace

Settings& Get() {
    static Settings s;
    return s;
}

namespace {
// the vanilla visuals: each Red Skies visual setting and its value in the original game's look. Left alone: the
// output (display, upscaler, frame generation, HDR), the HUD's layout, the controls and the game's options
#define RS_VANILLA(X)                                                                                                  \
    X(modern_target_markers, false) X(upscale_videos, false) X(replace_movies, false) X(custom_meshes, false)           \
    X(custom_textures, false) X(local_materials, false) X(pom, false) X(material_maps, false) X(rt_shadows, false)      \
    X(rt_ao, false) X(rt_gi, false) X(raster_bent_normals, false) X(raster_ssilvb, false) X(raster_probes, false)      \
    X(raster_sky_ibl, false) X(raster_sssr, false) X(raster_planar, false) X(anisotropic_ggx, false)                   \
    X(modern_sky, false) X(motion_blur, false) X(bloom, false) X(lens_flare, false) X(auto_exposure, false)            \
    X(contrails, false) X(terrain_mist, false) X(god_rays, false) X(particle_system, std::string("vanilla"))           \
    X(gpu_particles, false) X(heat_distortion, false) X(particle_turbulence, false) X(cloud_wisps, false)              \
    X(tracer_smoke, false) X(particle_environment, false)                                    \
    X(smoke_lighting, false) X(surface_detail, false) X(film_look, std::string("off")) X(film_grain, 0u)              \
    X(vignette, 0u) X(region_grade, false) X(lens_softness, 0u) X(shockwaves, false) X(explosion_debris, false)       \
    X(debris_physics, false) X(light_halos, 0u) X(glossy_planes, false) X(water_caustics, false)                      \
    X(ground_cover, false) X(grass_blades, false) X(moss_blades, false) X(foliage_sway, 0u) X(air_asset_wakes, false) \
    X(effect_wake, 0u) X(vapour_trails, false) X(light_shafts, 0u) X(depth_of_field, false)                           \
    X(rain, std::string("off")) X(exhaust_haze, false) X(soft_particles, false) X(effect_lights, false)               \
    X(modern_boost, false) X(lens_water, false) X(water_spray, false) X(aircraft_water_wake, 0u)                      \
    X(coastal_simulation, false) X(coastal_spray, false) X(cloud_shadows, false) X(modern_fog, false)                 \
    X(draw_distance, 100u) X(rt_reflections, false) X(modern_water, false)

std::atomic<bool> g_vanilla{false}, g_vanilla_asked{false};
Settings g_own;  // the player's own values of the vanilla visuals' settings while they are on

// s with the player's own values put back: those still at the vanilla value (one changed meanwhile is kept)
void PutBackOwn(Settings& s) {
#define RS_BACK(f, v) if (s.f == v) s.f = g_own.f;
    RS_VANILLA(RS_BACK)
#undef RS_BACK
}
}  // namespace

namespace {
struct VegPreset {
    const char *name, *detail, *moss, *trans, *flowers, *shadows;
    uint32_t density, moss_density, moss_distance, rate;
    float budget;
};
constexpr VegPreset kVegPresets[] = {
    {"performance", "simple", "material", "approximate", "sparse", "analytical", 50, 50, 30, 15, 0.5f},
    {"balanced", "medium", "hybrid", "on", "medium", "analytical", 75, 75, 40, 20, 1.0f},
    {"high", "detailed", "hybrid", "on", "high", "cached", 100, 100, 60, 30, 2.0f},
    {"ultra", "detailed", "leaves", "on", "high", "detailed", 150, 150, 100, 60, 3.0f}};
}  // namespace
void ApplyVegetationPreset(Settings& s, const std::string& name) {
    for (const VegPreset& p : kVegPresets) {
        if (name != p.name) continue;
        s.ground_cover = s.grass_blades = s.moss_blades = s.grass_species = true;
        s.grass_height = s.grass_width = s.moss_height = s.moss_width = s.grass_coverage = 100;
        s.grass_distance = 500;
        s.grass_density = p.density, s.moss_density = p.moss_density, s.moss_distance = p.moss_distance;
        s.grass_detail = p.detail, s.moss_mode = p.moss, s.grass_transmission = p.trans, s.vegetation_flowers = p.flowers;
        s.vegetation_shadows = p.shadows, s.vegetation_wind_rate = p.rate, s.vegetation_budget = p.budget;
        s.grass_propwash = s.grass_blast = s.vegetation_damage = true;
        s.vegetation_quality = name;
    }
}
std::string VegetationPreset(const Settings& s) {
    for (const VegPreset& p : kVegPresets)
        if (s.ground_cover && s.grass_blades && s.moss_blades && s.grass_species && s.grass_height == 100 && s.grass_width == 100 &&
            s.moss_height == 100 && s.moss_width == 100 && s.grass_coverage == 100 && s.grass_distance == 500 &&
            s.grass_density == p.density && s.moss_density == p.moss_density && s.moss_distance == p.moss_distance &&
            s.grass_detail == p.detail && s.moss_mode == p.moss && s.grass_transmission == p.trans &&
            s.vegetation_flowers == p.flowers && s.vegetation_shadows == p.shadows && s.vegetation_wind_rate == p.rate &&
            s.vegetation_budget == p.budget && s.grass_propwash && s.grass_blast && s.vegetation_damage)
            return p.name;
    return "custom";
}

bool VanillaVisuals() { return g_vanilla.load(); }
void RequestVanillaToggle() { g_vanilla_asked = true; }
bool TakeVanillaToggle() { return g_vanilla_asked.exchange(false); }

void SetVanillaVisuals(bool on) {
    if (on == g_vanilla.load()) return;
    Settings& s = Get();
    if (on) {
#define RS_SET(f, v) g_own.f = s.f, s.f = v;
        RS_VANILLA(RS_SET)
#undef RS_SET
    } else {
        PutBackOwn(s);
    }
    g_vanilla = on;
    LOGR("visuals: %s", on ? "vanilla" : "Red Skies");
}

namespace {
// the defaults, as they were before the settings file first loaded
struct Defaults {
    bool taken = false;
    Settings settings;
    std::vector<uint32_t> options;  // kGame.options in order, a flag as 0 or 1
} g_defaults;
}  // namespace

void Load() {
    Settings& s = Get();
    if (!g_defaults.taken) {
        g_defaults.taken = true;
        g_defaults.settings = s;
        for (const Option& o : kGame.options) g_defaults.options.push_back(o.flag ? uint32_t(*o.flag) : *o.value);
    }
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {
        return;
    }
    std::string mode = t["display_mode"].value_or(std::string(kModes[uint32_t(s.display_mode)]));
    for (uint32_t i = 0; i < 3; i++)
        if (mode == kModes[i]) s.display_mode = DisplayMode(i);
    s.width = t["width"].value_or(s.width);
    s.height = t["height"].value_or(s.height);
    s.render_percent = t["render_percent"].value_or(s.render_percent);
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    s.interface_animations = std::min(2u, t["interface_animations"].value_or(s.interface_animations));
    s.vsync = t["vsync"].value_or(s.vsync);
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    s.original_aspect = t["original_aspect"].value_or(s.original_aspect);
    s.modern_target_markers = t["modern_target_markers"].value_or(s.modern_target_markers);
    s.hud_texture_override = t["hud_texture_override"].value_or(s.hud_texture_override);
    s.fit_hud = t["fit_hud"].value_or(s.fit_hud);
    s.hud_scale = std::clamp(t["hud_scale"].value_or(s.hud_scale), 50u, 200u);
    s.overlay_scale = std::clamp(t["overlay_scale"].value_or(s.overlay_scale), 50u, 300u);
    s.screenshot_key = std::clamp(t["screenshot_key"].value_or(s.screenshot_key), 1u, 254u);
    s.vanilla_key = std::clamp(t["vanilla_key"].value_or(s.vanilla_key), 1u, 254u);
    s.screenshot_hdr = std::min(t["screenshot_hdr"].value_or(s.screenshot_hdr), 2u);
    s.screenshot_hdr_format = std::min(t["screenshot_hdr_format"].value_or(s.screenshot_hdr_format), 2u);
    s.upscale_videos = t["upscale_videos"].value_or(s.upscale_videos);
    s.replace_movies = t["replace_movies"].value_or(s.replace_movies);
    s.skip_intro = t["skip_intro"].value_or(s.skip_intro);
    s.dump_video_codec = std::min(t["dump_video_codec"].value_or(s.dump_video_codec), 2u);
    s.dump_video_format = std::min(t["dump_video_format"].value_or(s.dump_video_format), 1u);
    s.mesh_quality = std::clamp(t["mesh_quality"].value_or(s.mesh_quality), 0u, 3u);
    s.mesh_lod_quality = t["mesh_lod_quality"].value_or(s.mesh_lod_quality);
    if (s.mesh_lod_quality >= s.mesh_quality) s.mesh_lod_quality = 3;
    s.mesh_lod_distance = std::clamp(t["mesh_lod_distance"].value_or(s.mesh_lod_distance), 50u, 20000u);
    s.clean_model = t["clean_model"].value_or(s.clean_model);
    s.upscale_model = t["upscale_model"].value_or(s.upscale_model);
    s.material_replacements = t["material_replacements"].value_or(s.material_replacements);
    s.local_materials = t["local_materials"].value_or(s.local_materials);
    s.material_ai = std::min(t["material_ai"].value_or(s.material_ai), 3u);
    s.pom = t["pom"].value_or(s.pom);
    s.pom_invert = t["pom_invert"].value_or(s.pom_invert);
    s.pom_depth = std::clamp(t["pom_depth"].value_or(s.pom_depth), 0u, 8u);
    s.pom_steps = std::clamp(t["pom_steps"].value_or(s.pom_steps), 8u, 48u);
    s.roughness_scale = std::clamp(t["roughness_scale"].value_or(s.roughness_scale), 0u, 200u);
    s.metal_scale = std::clamp(t["metal_scale"].value_or(s.metal_scale), 0u, 200u);
    s.normal_only = t["normal_only"].value_or(s.normal_only);
    s.normal_invert = t["normal_invert"].value_or(s.normal_invert);
    s.normal_radius = std::clamp(t["normal_radius"].value_or(s.normal_radius), 1u, 4u);
    s.local_meshes = t["local_meshes"].value_or(s.local_meshes);
    s.delete_source_pngs = t["delete_source_pngs"].value_or(s.delete_source_pngs);
    s.local_textures = t["local_textures"].value_or(s.local_textures);
    s.custom_meshes = t["custom_meshes"].value_or(s.custom_meshes);
    s.mesh_gpu_cache = t["mesh_gpu_cache"].value_or(s.mesh_gpu_cache);
    s.rt_reuse_scene = t["rt_reuse_scene"].value_or(s.rt_reuse_scene);
    s.rt_light_divisor = std::clamp(t["rt_light_divisor"].value_or(s.rt_light_divisor), 2u, 4u);
    s.cloud_divisor = std::clamp(t["cloud_divisor"].value_or(s.cloud_divisor), 2u, 4u);
    s.mist_samples = std::clamp(t["mist_samples"].value_or(s.mist_samples), 8u, 32u);
    s.ocean_hz = std::min(t["ocean_hz"].value_or(s.ocean_hz), 120u);
    s.coast_hz = std::min(t["coast_hz"].value_or(s.coast_hz), 120u);
    if (s.ocean_hz) s.ocean_hz = std::max(s.ocean_hz, 30u);
    if (s.coast_hz) s.coast_hz = std::max(s.coast_hz, 20u);
    s.post_divisor = std::clamp(t["post_divisor"].value_or(s.post_divisor), 2u, 4u);
    s.effect_light_budget = std::clamp(t["effect_light_budget"].value_or(s.effect_light_budget), 8u, 48u);
    s.reflection_quality = std::clamp(t["reflection_quality"].value_or(s.reflection_quality), 0u, 2u);
    s.effects_profile = std::min(t["effects_profile"].value_or(s.effects_profile),2u);
    s.adaptive_effects = t["adaptive_effects"].value_or(s.adaptive_effects);
    s.effects_gpu_budget = std::clamp(t["effects_gpu_budget"].value_or(s.effects_gpu_budget), 4u, 24u);
    s.dump_meshes = t["dump_meshes"].value_or(s.dump_meshes);
    s.custom_textures = t["custom_textures"].value_or(s.custom_textures);
    s.async_shaders = t["async_shaders"].value_or(s.async_shaders);
    s.dump_textures = t["dump_textures"].value_or(s.dump_textures);
    s.texture_dump_sorted = t["texture_dump_sorted"].value_or(s.texture_dump_sorted);
    s.texture_dump_format = std::min(t["texture_dump_format"].value_or(s.texture_dump_format), 1u);
    s.shader_compiler = t["shader_compiler"].value_or(s.shader_compiler);
    // Older builds wrote a fixed boolean even when the user never picked a mode.
    s.lighting_mode = t["lighting_mode"].value_or(std::string("auto"));
    if (s.lighting_mode != "dxr" && s.lighting_mode != "raster") s.lighting_mode = "auto";
    s.raster_bent_normals = t["raster_bent_normals"].value_or(s.raster_bent_normals);
    s.raster_ssilvb = t["raster_ssilvb"].value_or(s.raster_ssilvb);
    s.raster_probes = t["raster_probes"].value_or(s.raster_probes);
    s.raster_sky_ibl = t["raster_sky_ibl"].value_or(s.raster_sky_ibl);
    s.raster_sssr = t["raster_sssr"].value_or(s.raster_sssr);
    s.raster_planar = t["raster_planar"].value_or(s.raster_planar);
    s.raster_hiz = t["raster_hiz"].value_or(s.raster_hiz);
    s.raster_temporal = t["raster_temporal"].value_or(s.raster_temporal);
    s.anisotropic_ggx = t["anisotropic_ggx"].value_or(s.anisotropic_ggx);
    s.rt_shadows = t["rt_shadows"].value_or(s.rt_shadows);
    s.rt_shadow_strength = std::min(t["rt_shadow_strength"].value_or(s.rt_shadow_strength), 100u);
    s.rt_soft_shadows = t["rt_soft_shadows"].value_or(s.rt_soft_shadows);
    s.rt_shadow_sun_size = std::clamp(t["rt_shadow_sun_size"].value_or(s.rt_shadow_sun_size), 25u, 1000u);
    s.rt_shadow_bias = std::clamp(t["rt_shadow_bias"].value_or(s.rt_shadow_bias), 10u, 400u);
    s.rt_shadow_filter = std::min(t["rt_shadow_filter"].value_or(s.rt_shadow_filter), 200u);
    s.rt_shadow_grace = std::clamp(t["rt_shadow_grace"].value_or(s.rt_shadow_grace), 3u, 240u);
    s.rt_shadow_memory = std::clamp(t["rt_shadow_memory"].value_or(s.rt_shadow_memory), 5u, 300u);
    s.rt_shadow_memory_tris = std::clamp(t["rt_shadow_memory_tris"].value_or(s.rt_shadow_memory_tris), 1u, 32u);
    s.rt_cutout_detail = std::clamp(t["rt_cutout_detail"].value_or(s.rt_cutout_detail), 64u, 512u);
    s.subtitles = t["subtitles"].value_or(s.subtitles);
    s.subtitles_language = t["subtitles_language"].value_or(s.subtitles_language);
    s.subtitles_positional = t["subtitles_positional"].value_or(s.subtitles_positional);
    s.subtitle_speaker_names = t["subtitle_speaker_names"].value_or(s.subtitle_speaker_names);
    s.closed_captions = t["closed_captions"].value_or(s.closed_captions);
    s.music_captions = t["music_captions"].value_or(s.music_captions);
    s.ui_captions = t["ui_captions"].value_or(s.ui_captions);
    s.subtitle_size = std::clamp(t["subtitle_size"].value_or(s.subtitle_size), 50u, 300u);
    s.subtitle_background = std::min(t["subtitle_background"].value_or(s.subtitle_background), 100u);
    s.rt_ao = t["rt_ao"].value_or(s.rt_ao);
    s.rt_gi = t["rt_gi"].value_or(s.rt_gi);
    s.rt_ao_strength = std::min(t["rt_ao_strength"].value_or(s.rt_ao_strength), 300u);
    s.rt_gi_strength = std::min(t["rt_gi_strength"].value_or(s.rt_gi_strength), 300u);
    s.modern_sky = t["modern_sky"].value_or(s.modern_sky);
    s.cloud_coverage = std::min(t["cloud_coverage"].value_or(s.cloud_coverage), 100u);
    s.cloud_bottom = std::clamp(t["cloud_bottom"].value_or(s.cloud_bottom), 100u, 20000u);
    s.cloud_top = std::clamp(t["cloud_top"].value_or(s.cloud_top), s.cloud_bottom + 100u, 30000u);
    s.cloud_shadows = t["cloud_shadows"].value_or(s.cloud_shadows);
    s.effect_lights = t["effect_lights"].value_or(s.effect_lights);
    s.effect_light_strength = std::min(t["effect_light_strength"].value_or(s.effect_light_strength), 300u);
    s.lens_water = t["lens_water"].value_or(s.lens_water);
    s.modern_boost = t["modern_boost"].value_or(s.modern_boost);
    s.soft_particles = t["soft_particles"].value_or(s.soft_particles);
    s.soft_particle_depth = std::clamp(t["soft_particle_depth"].value_or(s.soft_particle_depth), 25u, 400u);
    s.motion_blur = t["motion_blur"].value_or(s.motion_blur);
    s.motion_blur_strength = std::min(t["motion_blur_strength"].value_or(s.motion_blur_strength), 200u);
    s.bloom = t["bloom"].value_or(s.bloom);
    s.bloom_strength = std::min(t["bloom_strength"].value_or(s.bloom_strength), 200u);
    s.lens_flare = t["lens_flare"].value_or(s.lens_flare);
    s.auto_exposure = t["auto_exposure"].value_or(s.auto_exposure);
    s.contrails = t["contrails"].value_or(s.contrails);
    s.trail_dynamic = t["trail_dynamic"].value_or(s.trail_dynamic);
    s.contrail_width = std::clamp(t["contrail_width"].value_or(s.contrail_width), 25u, 400u);
    s.contrail_density = std::clamp(t["contrail_density"].value_or(s.contrail_density), 0u, 400u);
    s.contrail_length = std::clamp(t["contrail_length"].value_or(s.contrail_length), 25u, 400u);
    s.vapour_width = std::clamp(t["vapour_width"].value_or(s.vapour_width), 25u, 400u);
    s.vapour_density = std::clamp(t["vapour_density"].value_or(s.vapour_density), 0u, 400u);
    s.vapour_length = std::clamp(t["vapour_length"].value_or(s.vapour_length), 25u, 400u);
    s.terrain_mist = t["terrain_mist"].value_or(s.terrain_mist);
    s.terrain_mist_strength = std::min(t["terrain_mist_strength"].value_or(s.terrain_mist_strength), 300u);
    s.god_rays = t["god_rays"].value_or(s.god_rays);
    s.god_rays_strength = std::min(t["god_rays_strength"].value_or(s.god_rays_strength), 200u);
    s.smoke_lighting = t["smoke_lighting"].value_or(s.smoke_lighting);
    s.particle_system = t["particle_system"].value_or(s.particle_system);
    // (modern and realistic, merged since, are redskies too)
    if (s.particle_system != "vanilla" && s.particle_system != "enhanced") s.particle_system = "redskies";
    s.particle_quality = t["particle_quality"].value_or(s.particle_quality);
    if (s.particle_quality != "low" && s.particle_quality != "medium" && s.particle_quality != "ultra" &&
        s.particle_quality != "cinematic")
        s.particle_quality = "high";
    s.gpu_particles = t["gpu_particles"].value_or(s.gpu_particles);
    s.particle_budget = t["particle_budget"].value_or(s.particle_budget);
    if (s.particle_budget != "fixed") s.particle_budget = "adaptive";
    s.volumetric_explosions = std::min(t["volumetric_explosions"].value_or(s.volumetric_explosions), 4u);
    s.volumetric_smoke = std::min(t["volumetric_smoke"].value_or(s.volumetric_smoke), 4u);
    s.particle_lighting = t["particle_lighting"].value_or(s.particle_lighting);
    s.particle_shadows = std::min(t["particle_shadows"].value_or(s.particle_shadows), 4u);
    s.heat_distortion = t["heat_distortion"].value_or(s.heat_distortion);
    s.particle_collision = t["particle_collision"].value_or(s.particle_collision);
    if (s.particle_collision != "off" && s.particle_collision != "depth" && s.particle_collision != "world")
        s.particle_collision = "hybrid";
    s.particle_turbulence = t["particle_turbulence"].value_or(s.particle_turbulence);
    s.cloud_wisps = t["cloud_wisps"].value_or(s.cloud_wisps);
    s.cloud_wisp_streaks = std::min(t["cloud_wisp_streaks"].value_or(s.cloud_wisp_streaks), 300u);
    s.cloud_wisp_width = std::clamp(t["cloud_wisp_width"].value_or(s.cloud_wisp_width), 25u, 200u);
    s.cloud_wisp_amount = std::min(t["cloud_wisp_amount"].value_or(s.cloud_wisp_amount), 400u);
    s.cloud_wisp_dynamic = t["cloud_wisp_dynamic"].value_or(s.cloud_wisp_dynamic);
    s.tracer_smoke = t["tracer_smoke"].value_or(s.tracer_smoke);
    s.tracer_smoke_amount = std::min(t["tracer_smoke_amount"].value_or(s.tracer_smoke_amount), 300u);
    s.tracer_smoke_width = std::clamp(t["tracer_smoke_width"].value_or(s.tracer_smoke_width), 25u, 300u);
    s.particle_environment = t["particle_environment"].value_or(s.particle_environment);
    s.fluid_simulation = t["fluid_simulation"].value_or(s.fluid_simulation);
    if (s.fluid_simulation != "selective" && s.fluid_simulation != "full") s.fluid_simulation = "off";
    // (nvidia_flow, the switch before it, is not read: it was on by default, and Flow's results came by readback)
    s.fluid_solver = t["fluid_solver"].value_or(s.fluid_solver);
    if (s.fluid_solver != "flow") s.fluid_solver = "native";
    s.particle_upscale = t["particle_upscale"].value_or(s.particle_upscale);
    if (s.particle_upscale != "after") s.particle_upscale = "before";
    s.particle_temporal = t["particle_temporal"].value_or(s.particle_temporal);
    s.air_field = t["air_field"].value_or(s.air_field);
    s.async_particles = t["async_particles"].value_or(s.async_particles);
    s.physx_debris = t["physx_debris"].value_or(s.physx_debris);
    s.blast_wreckage = t["blast_wreckage"].value_or(s.blast_wreckage);
    s.particle_diagnostics = t["particle_diagnostics"].value_or(s.particle_diagnostics);
    s.particle_draw_distance = std::clamp(t["particle_draw_distance"].value_or(s.particle_draw_distance), 250u, 8000u);
    s.surface_detail = t["surface_detail"].value_or(s.surface_detail);
    s.surface_detail_strength = std::min(t["surface_detail_strength"].value_or(s.surface_detail_strength), 200u);
    s.material_maps = t["material_maps"].value_or(s.material_maps);
    s.material_bumps = std::min(t["material_bumps"].value_or(s.material_bumps), 200u);
    s.material_shine = std::min(t["material_shine"].value_or(s.material_shine), 200u);
    s.material_gloss = std::min(t["material_gloss"].value_or(s.material_gloss), 200u);
    s.film_look = t["film_look"].value_or(s.film_look);
    s.region_grade = t["region_grade"].value_or(s.region_grade);
    s.region_grade_strength = std::min(t["region_grade_strength"].value_or(s.region_grade_strength), 100u);
    s.lens_softness = std::min(t["lens_softness"].value_or(s.lens_softness), 100u);
    s.shockwaves = t["shockwaves"].value_or(s.shockwaves);
    s.explosion_debris = t["explosion_debris"].value_or(s.explosion_debris);
    s.debris_physics = t["debris_physics"].value_or(s.debris_physics);
    s.diagnostics = t["diagnostics"].value_or(s.diagnostics);
    s.cpu_profile = t["cpu_profile"].value_or(s.cpu_profile);
    s.debris_lifetime = std::clamp(t["debris_lifetime"].value_or(s.debris_lifetime), 1u, 10u);
    s.debris_amount = std::clamp(t["debris_amount"].value_or(s.debris_amount), 25u, 200u);
    s.light_halos = std::min(t["light_halos"].value_or(s.light_halos), 200u);
    s.glossy_planes = t["glossy_planes"].value_or(s.glossy_planes);
    s.water_caustics = t["water_caustics"].value_or(s.water_caustics);
    s.ground_cover = t["ground_cover"].value_or(s.ground_cover);
    s.grass_blades = t["grass_blades"].value_or(s.grass_blades);
    s.moss_blades = t["moss_blades"].value_or(s.moss_blades);
    s.grass_height = std::clamp(t["grass_height"].value_or(s.grass_height), 25u, 1500u);
    s.grass_density = std::clamp(t["grass_density"].value_or(s.grass_density), 25u, 800u);
    s.grass_distance = std::clamp(t["grass_distance"].value_or(s.grass_distance), 40u, 10000u);
    s.grass_width = std::clamp(t["grass_width"].value_or(s.grass_width), 25u, 1000u);
    s.grass_coverage = std::clamp(t["grass_coverage"].value_or(s.grass_coverage), 50u, 300u);
    s.moss_height = std::clamp(t["moss_height"].value_or(s.moss_height), 25u, 1500u);
    s.moss_density = std::clamp(t["moss_density"].value_or(s.moss_density), 25u, 800u);
    s.moss_distance = std::clamp(t["moss_distance"].value_or(s.moss_distance), 10u, 10000u);
    s.moss_width = std::clamp(t["moss_width"].value_or(s.moss_width), 25u, 1000u);
    {
        auto pick = [&](const char* key, std::string& v, std::initializer_list<const char*> of) {
            const std::string got = t[key].value_or(v);
            for (const char* o : of) if (got == o) { v = got; return; }
        };
        pick("moss_mode", s.moss_mode, {"material", "hybrid", "leaves"});
        s.grass_species = t["grass_species"].value_or(s.grass_species);
        pick("vegetation_flowers", s.vegetation_flowers, {"off", "sparse", "medium", "high"});
        pick("grass_transmission", s.grass_transmission, {"off", "approximate", "on"});
        s.grass_propwash = t["grass_propwash"].value_or(s.grass_propwash);
        s.grass_blast = t["grass_blast"].value_or(s.grass_blast);
        s.vegetation_damage = t["vegetation_damage"].value_or(s.vegetation_damage);
        pick("vegetation_shadows", s.vegetation_shadows, {"analytical", "cached", "detailed"});
        pick("grass_detail", s.grass_detail, {"simple", "medium", "detailed"});
        s.vegetation_wind_rate = std::clamp(t["vegetation_wind_rate"].value_or(s.vegetation_wind_rate), 15u, 60u);
        s.vegetation_budget = std::clamp(t["vegetation_budget"].value_or(s.vegetation_budget), 0.0f, 16.0f);
        pick("vegetation_season", s.vegetation_season, {"summer", "spring", "autumn", "winter"});
        pick("vegetation_backend", s.vegetation_backend, {"auto", "mesh", "work_graph"});
        // a preset named in the file is what it says; without one, the values as they are
        std::string quality = "custom";
        pick("vegetation_quality", quality, {"custom", "performance", "balanced", "high", "ultra"});
        ApplyVegetationPreset(s, quality);
        s.vegetation_quality = VegetationPreset(s);
    }
    s.foliage_sway = std::min(t["foliage_sway"].value_or(s.foliage_sway), 200u);
    s.wind_strength = std::min(t["wind_strength"].value_or(s.wind_strength), 200u);
    s.wind_variation = std::min(t["wind_variation"].value_or(s.wind_variation), 200u);
    s.wind_gusts = std::min(t["wind_gusts"].value_or(s.wind_gusts), 200u);
    s.air_asset_wakes = t["air_asset_wakes"].value_or(s.air_asset_wakes);
    s.air_wake_budget = std::clamp(t["air_wake_budget"].value_or(s.air_wake_budget), 4u, 12u);
    s.effect_wake = std::min(t["effect_wake"].value_or(s.effect_wake), 200u);
    s.vapour_trails = t["vapour_trails"].value_or(s.vapour_trails);
    s.light_shafts = std::min(t["light_shafts"].value_or(s.light_shafts), 200u);
    if (s.film_look != "technicolor" && s.film_look != "newsreel" && s.film_look != "noir" && s.film_look != "vivid")
        s.film_look = "off";
    s.film_grain = std::min(t["film_grain"].value_or(s.film_grain), 100u);
    s.vignette = std::min(t["vignette"].value_or(s.vignette), 100u);
    s.depth_of_field = t["depth_of_field"].value_or(s.depth_of_field);
    s.rain = t["rain"].value_or(s.rain);
    if (s.rain != "on" && s.rain != "off") s.rain = "auto";
    s.exhaust_haze = t["exhaust_haze"].value_or(s.exhaust_haze);
    s.water_spray = t["water_spray"].value_or(s.water_spray);
    s.aircraft_water_wake = std::min(t["aircraft_water_wake"].value_or(s.aircraft_water_wake), 200u);
    s.aircraft_wake_height = std::clamp(t["aircraft_wake_height"].value_or(s.aircraft_wake_height), 5u, 40u);
    s.aircraft_wake_budget = std::clamp(t["aircraft_wake_budget"].value_or(s.aircraft_wake_budget), 4u, 16u);
    s.spray_strength = std::min(t["spray_strength"].value_or(s.spray_strength), 400u);
    s.lens_water_density = std::min(t["lens_water_density"].value_or(s.lens_water_density), 300u);
    s.weather = t["weather"].value_or(s.weather);
    if (s.weather != "fixed") s.weather = "auto";
    s.cirrus_coverage = std::min(t["cirrus_coverage"].value_or(s.cirrus_coverage), 100u);
    s.sky_dome = t["sky_dome"].value_or(s.sky_dome);
    s.sky_dome_strength = std::min(t["sky_dome_strength"].value_or(s.sky_dome_strength), 100u);
    s.hdr = t["hdr"].value_or(s.hdr);
    if (s.hdr != "off") s.hdr = "auto";
    s.hdr_paper_white = std::clamp(t["hdr_paper_white"].value_or(s.hdr_paper_white), 80u, 500u);
    s.hdr_peak = std::min(t["hdr_peak"].value_or(s.hdr_peak), 10000u);
    if (s.hdr_peak != 0) s.hdr_peak = std::max(s.hdr_peak, 80u);
    s.hdr_highlights = std::min(t["hdr_highlights"].value_or(s.hdr_highlights), 100u);
    s.modern_fog = t["modern_fog"].value_or(s.modern_fog);
    s.fast_clouds = t["fast_clouds"].value_or(s.fast_clouds);
    s.rt_shadow_samples = std::clamp(t["rt_shadow_samples"].value_or(s.rt_shadow_samples), 1u, 4u);
    s.rt_cutout_geometry = t["rt_cutout_geometry"].value_or(s.rt_cutout_geometry);
    s.coast_collect_interval = std::clamp(t["coast_collect_interval"].value_or(s.coast_collect_interval), 1u, 8u);
    s.coastal_simulation = t["coastal_simulation"].value_or(s.coastal_simulation);
    s.coastal_spray = t["coastal_spray"].value_or(s.coastal_spray);
    s.effects_distance = std::clamp(t["effects_distance"].value_or(s.effects_distance), 500u, 3000u);
    s.effects_segments = std::clamp(t["effects_segments"].value_or(s.effects_segments), 8u, 96u);
    s.fog_distance = std::min(t["fog_distance"].value_or(s.fog_distance), 200000u);
    s.horizon_haze = std::min(t["horizon_haze"].value_or(s.horizon_haze), 100u);
    s.draw_distance = std::clamp(t["draw_distance"].value_or(s.draw_distance), 100u, 500u);
    s.rt_reflections = t["rt_reflections"].value_or(s.rt_reflections);
    s.modern_water = t["modern_water"].value_or(s.modern_water);
    s.water_wind = std::clamp(t["water_wind"].value_or(s.water_wind), 1u, 30u);
    s.water_choppiness = std::min(t["water_choppiness"].value_or(s.water_choppiness), 200u);
    s.water_foam = std::min(t["water_foam"].value_or(s.water_foam), 100u);
    s.upscaler = t["upscaler"].value_or(s.upscaler);
    if (s.upscaler != "dlss" && s.upscaler != "fsr" && s.upscaler != "xess" && s.upscaler != "off") s.upscaler = "auto";
    s.upscaler_quality = t["upscaler_quality"].value_or(s.upscaler_quality);
    if (s.upscaler_quality != "native" && s.upscaler_quality != "balanced" && s.upscaler_quality != "performance" &&
        s.upscaler_quality != "ultra_performance")
        s.upscaler_quality = "quality";
    s.upscaler_sharpness = std::min(t["upscaler_sharpness"].value_or(s.upscaler_sharpness), 100u);
    // the old Graphics > Sharpening (sharpening, the presented frame's RCAS) is the same setting now: the stronger
    // of the two is kept, and the next save drops the old key
    if (auto old = t["sharpening"].value<uint32_t>()) s.upscaler_sharpness = std::max(s.upscaler_sharpness, std::min(*old, 100u));
    s.frame_generation = t["frame_generation"].value_or(s.frame_generation);
    if (s.frame_generation != "auto" && s.frame_generation != "2x" && s.frame_generation != "3x" &&
        s.frame_generation != "4x" && s.frame_generation != "5x" && s.frame_generation != "6x")
        s.frame_generation = "off";
    s.frame_generator = t["frame_generator"].value_or(s.frame_generator);
    if (s.frame_generator != "dlss" && s.frame_generator != "fsr" && s.frame_generator != "xess")
        s.frame_generator = "auto";
    s.low_latency = t["low_latency"].value_or(s.low_latency);
    if (s.low_latency != "off" && s.low_latency != "boost") s.low_latency = "on";
    s.frame_limiter = t["frame_limiter"].value_or(s.frame_limiter);
    if (s.frame_limiter != "precise") s.frame_limiter = "auto";
    s.vrr_cap = t["vrr_cap"].value_or(s.vrr_cap);
    s.max_frame_latency = std::clamp(t["max_frame_latency"].value_or(s.max_frame_latency), 1u, 3u);
    s.timer_resolution = t["timer_resolution"].value_or(s.timer_resolution);
    s.mmcss = t["mmcss"].value_or(s.mmcss);
    s.high_priority = t["high_priority"].value_or(s.high_priority);
    if (s.shader_compiler != "fxc") s.shader_compiler = "auto";
    s.join_ip = t["join_ip"].value_or(s.join_ip);
    s.game_path = t["game_path"].value_or(s.game_path);
    s.accepted_release = t["accepted_release"].value_or(s.accepted_release);
    s.audio_output = std::min(t["audio_output"].value_or(s.audio_output), audio::kOutputMono);
    s.language = std::clamp(t["language"].value_or(s.language), 1u, 8u);
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
    audio::SetOutputMode(s.audio_output);
    logx::SetEnabled(s.diagnostics);
}

void ResetToDefaults(const std::vector<std::string>& keep) {
    if (!g_defaults.taken) return;
    g_vanilla = false;
    Settings& s = Get();
    Settings d = g_defaults.settings;
    d.game_path = s.game_path;
    d.accepted_release = s.accepted_release;
    s = d;
    for (size_t i = 0; i < kGame.options.size() && i < g_defaults.options.size(); i++) {
        const Option& o = kGame.options[i];
        if (std::find(keep.begin(), keep.end(), o.key) != keep.end()) continue;
        if (o.flag) *o.flag = g_defaults.options[i] != 0;
        else *o.value = g_defaults.options[i];
    }
    audio::SetOutputMode(s.audio_output);
    logx::SetEnabled(s.diagnostics);
}

namespace {

toml::table Table(const Settings& s) {
    toml::table t{{"display_mode", kModes[uint32_t(s.display_mode)]},
                  {"width", int64_t(s.width)},
                  {"height", int64_t(s.height)},
                  {"render_percent", int64_t(s.render_percent)},
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"interface_animations", int64_t(s.interface_animations)},
                  {"vsync", s.vsync},
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"original_aspect", s.original_aspect},
                  {"modern_target_markers", s.modern_target_markers},
                  {"hud_texture_override", s.hud_texture_override},
                  {"fit_hud", s.fit_hud},
                  {"hud_scale", int64_t(s.hud_scale)},
                  {"overlay_scale", int64_t(s.overlay_scale)},
                  {"screenshot_key", int64_t(s.screenshot_key)},
                  {"vanilla_key", int64_t(s.vanilla_key)},
                  {"screenshot_hdr", int64_t(s.screenshot_hdr)},
                  {"screenshot_hdr_format", int64_t(s.screenshot_hdr_format)},
                  {"upscale_videos", s.upscale_videos},
                  {"replace_movies", s.replace_movies},
                  {"skip_intro", s.skip_intro},
                  {"dump_video_codec", int64_t(s.dump_video_codec)},
                  {"dump_video_format", int64_t(s.dump_video_format)},
                  {"mesh_quality", s.mesh_quality},
                  {"mesh_lod_quality", s.mesh_lod_quality},
                  {"mesh_lod_distance", s.mesh_lod_distance},
                  {"clean_model", s.clean_model},
                  {"upscale_model", s.upscale_model},
                  {"material_replacements", s.material_replacements},
                  {"local_materials", s.local_materials},
                  {"material_ai", s.material_ai},
                  {"pom", s.pom},
                  {"pom_invert", s.pom_invert},
                  {"pom_depth", s.pom_depth},
                  {"pom_steps", s.pom_steps},
                  {"roughness_scale", s.roughness_scale},
                  {"metal_scale", s.metal_scale},
                  {"normal_only", s.normal_only},
                  {"normal_invert", s.normal_invert},
                  {"normal_radius", s.normal_radius},
                  {"local_meshes", s.local_meshes},
                  {"delete_source_pngs", s.delete_source_pngs},
                  {"local_textures", s.local_textures},
                  {"custom_meshes", s.custom_meshes},
                  {"mesh_gpu_cache", s.mesh_gpu_cache},
                  {"rt_reuse_scene", s.rt_reuse_scene},
                  {"rt_light_divisor", int64_t(s.rt_light_divisor)},
                  {"cloud_divisor", int64_t(s.cloud_divisor)},
                  {"mist_samples", int64_t(s.mist_samples)},
                  {"ocean_hz", int64_t(s.ocean_hz)},
                  {"coast_hz", int64_t(s.coast_hz)},
                  {"post_divisor", int64_t(s.post_divisor)},
                  {"effect_light_budget", int64_t(s.effect_light_budget)},
                  {"reflection_quality", int64_t(s.reflection_quality)},
                  {"effects_profile", int64_t(s.effects_profile)},
                  {"adaptive_effects", s.adaptive_effects},
                  {"effects_gpu_budget", int64_t(s.effects_gpu_budget)},
                  {"dump_meshes", s.dump_meshes},
                  {"custom_textures", s.custom_textures},
                  {"async_shaders", s.async_shaders},
                  {"dump_textures", s.dump_textures},
                  {"texture_dump_sorted", s.texture_dump_sorted},
                  {"texture_dump_format", int64_t(s.texture_dump_format)},
                  {"shader_compiler", s.shader_compiler},
                  {"lighting_mode", s.lighting_mode},
                  {"raster_bent_normals", s.raster_bent_normals},
                  {"raster_ssilvb", s.raster_ssilvb},
                  {"raster_probes", s.raster_probes},
                  {"raster_sky_ibl", s.raster_sky_ibl},
                  {"raster_sssr", s.raster_sssr},
                  {"raster_planar", s.raster_planar},
                  {"raster_hiz", s.raster_hiz},
                  {"raster_temporal", s.raster_temporal},
                  {"anisotropic_ggx", s.anisotropic_ggx},
                  {"rt_shadows", s.rt_shadows},
                  {"rt_shadow_strength", int64_t(s.rt_shadow_strength)},
                  {"rt_soft_shadows", s.rt_soft_shadows},
                  {"rt_shadow_sun_size", int64_t(s.rt_shadow_sun_size)},
                  {"rt_shadow_bias", int64_t(s.rt_shadow_bias)},
                  {"rt_shadow_filter", int64_t(s.rt_shadow_filter)},
                  {"rt_shadow_grace", int64_t(s.rt_shadow_grace)},
                  {"rt_shadow_memory", int64_t(s.rt_shadow_memory)},
                  {"rt_shadow_memory_tris", int64_t(s.rt_shadow_memory_tris)},
                  {"rt_cutout_detail", int64_t(s.rt_cutout_detail)},
                  {"subtitles", s.subtitles},
                  {"subtitles_language", s.subtitles_language},
                  {"subtitles_positional", s.subtitles_positional},
                  {"subtitle_speaker_names", s.subtitle_speaker_names},
                  {"closed_captions", s.closed_captions},
                  {"music_captions", s.music_captions},
                  {"ui_captions", s.ui_captions},
                  {"subtitle_size", int64_t(s.subtitle_size)},
                  {"subtitle_background", int64_t(s.subtitle_background)},
                  {"rt_ao", s.rt_ao},
                  {"rt_gi", s.rt_gi},
                  {"rt_ao_strength", int64_t(s.rt_ao_strength)},
                  {"rt_gi_strength", int64_t(s.rt_gi_strength)},
                  {"modern_sky", s.modern_sky},
                  {"cloud_coverage", int64_t(s.cloud_coverage)},
                  {"cloud_bottom", int64_t(s.cloud_bottom)},
                  {"cloud_top", int64_t(s.cloud_top)},
                  {"cloud_shadows", s.cloud_shadows},
                  {"cirrus_coverage", int64_t(s.cirrus_coverage)},
                  {"sky_dome", s.sky_dome},
                  {"sky_dome_strength", int64_t(s.sky_dome_strength)},
                  {"weather", s.weather},
                  {"effect_lights", s.effect_lights},
                  {"effect_light_strength", int64_t(s.effect_light_strength)},
                  {"lens_water", s.lens_water},
                  {"modern_boost", s.modern_boost},
                  {"soft_particles", s.soft_particles},
                  {"soft_particle_depth", int64_t(s.soft_particle_depth)},
                  {"motion_blur", s.motion_blur},
                  {"motion_blur_strength", s.motion_blur_strength},
                  {"bloom", s.bloom},
                  {"bloom_strength", s.bloom_strength},
                  {"lens_flare", s.lens_flare},
                  {"auto_exposure", s.auto_exposure},
                  {"contrails", s.contrails},
                  {"trail_dynamic", s.trail_dynamic},
                  {"contrail_width", int64_t(s.contrail_width)},
                  {"contrail_density", int64_t(s.contrail_density)},
                  {"contrail_length", int64_t(s.contrail_length)},
                  {"vapour_width", int64_t(s.vapour_width)},
                  {"vapour_density", int64_t(s.vapour_density)},
                  {"vapour_length", int64_t(s.vapour_length)},
                  {"terrain_mist", s.terrain_mist},
                  {"terrain_mist_strength", s.terrain_mist_strength},
                  {"god_rays", s.god_rays},
                  {"god_rays_strength", s.god_rays_strength},
                  {"smoke_lighting", s.smoke_lighting},
                  {"particle_system", s.particle_system},
                  {"particle_quality", s.particle_quality},
                  {"gpu_particles", s.gpu_particles},
                  {"particle_budget", s.particle_budget},
                  {"volumetric_explosions", int64_t(s.volumetric_explosions)},
                  {"volumetric_smoke", int64_t(s.volumetric_smoke)},
                  {"particle_lighting", s.particle_lighting},
                  {"particle_shadows", int64_t(s.particle_shadows)},
                  {"heat_distortion", s.heat_distortion},
                  {"particle_collision", s.particle_collision},
                  {"particle_turbulence", s.particle_turbulence},
                  {"cloud_wisps", s.cloud_wisps},
                  {"cloud_wisp_streaks", int64_t(s.cloud_wisp_streaks)},
                  {"cloud_wisp_width", int64_t(s.cloud_wisp_width)},
                  {"cloud_wisp_amount", int64_t(s.cloud_wisp_amount)},
                  {"cloud_wisp_dynamic", s.cloud_wisp_dynamic},
                  {"tracer_smoke", s.tracer_smoke},
                  {"tracer_smoke_amount", int64_t(s.tracer_smoke_amount)},
                  {"tracer_smoke_width", int64_t(s.tracer_smoke_width)},
                  {"particle_environment", s.particle_environment},
                  {"fluid_simulation", s.fluid_simulation},
                  {"fluid_solver", s.fluid_solver},
                  {"particle_upscale", s.particle_upscale},
                  {"particle_temporal", s.particle_temporal},
                  {"air_field", s.air_field},
                  {"async_particles", s.async_particles},
                  {"physx_debris", s.physx_debris},
                  {"blast_wreckage", s.blast_wreckage},
                  {"particle_diagnostics", s.particle_diagnostics},
                  {"particle_draw_distance", s.particle_draw_distance},
                  {"surface_detail", s.surface_detail},
                  {"surface_detail_strength", s.surface_detail_strength},
                  {"material_maps", s.material_maps},
                  {"material_bumps", s.material_bumps},
                  {"material_shine", s.material_shine},
                  {"material_gloss", s.material_gloss},
                  {"film_look", s.film_look},
                  {"film_grain", s.film_grain},
                  {"vignette", s.vignette},
                  {"region_grade", s.region_grade},
                  {"region_grade_strength", int64_t(s.region_grade_strength)},
                  {"lens_softness", int64_t(s.lens_softness)},
                  {"shockwaves", s.shockwaves},
                  {"explosion_debris", s.explosion_debris},
                  {"debris_physics", s.debris_physics},
                  {"diagnostics", s.diagnostics},
                  {"cpu_profile", s.cpu_profile},
                  {"debris_lifetime", int64_t(s.debris_lifetime)},
                  {"debris_amount", int64_t(s.debris_amount)},
                  {"light_halos", int64_t(s.light_halos)},
                  {"glossy_planes", s.glossy_planes},
                  {"water_caustics", s.water_caustics},
                  {"ground_cover", s.ground_cover},
                  {"grass_blades", s.grass_blades},
                  {"grass_height", int64_t(s.grass_height)},
                  {"grass_density", int64_t(s.grass_density)},
                  {"grass_distance", int64_t(s.grass_distance)},
                  {"grass_width", int64_t(s.grass_width)},
                  {"moss_blades", s.moss_blades},
                  {"moss_height", int64_t(s.moss_height)},
                  {"moss_density", int64_t(s.moss_density)},
                  {"moss_distance", int64_t(s.moss_distance)},
                  {"moss_width", int64_t(s.moss_width)},
                  {"moss_mode", s.moss_mode},
                  {"grass_species", s.grass_species},
                  {"vegetation_flowers", s.vegetation_flowers},
                  {"grass_transmission", s.grass_transmission},
                  {"grass_propwash", s.grass_propwash},
                  {"grass_blast", s.grass_blast},
                  {"vegetation_damage", s.vegetation_damage},
                  {"vegetation_shadows", s.vegetation_shadows},
                  {"grass_detail", s.grass_detail},
                  {"vegetation_wind_rate", int64_t(s.vegetation_wind_rate)},
                  {"vegetation_budget", s.vegetation_budget},
                  {"vegetation_season", s.vegetation_season},
                  {"vegetation_backend", s.vegetation_backend},
                  {"vegetation_quality", VegetationPreset(s)},
                  {"foliage_sway", int64_t(s.foliage_sway)},
                  {"wind_strength", int64_t(s.wind_strength)},
                  {"wind_variation", int64_t(s.wind_variation)},
                  {"wind_gusts", int64_t(s.wind_gusts)},
                  {"grass_coverage", int64_t(s.grass_coverage)},
                  {"effect_wake", int64_t(s.effect_wake)},
                  {"air_wake_budget", int64_t(s.air_wake_budget)},
                  {"air_asset_wakes", s.air_asset_wakes},
                  {"vapour_trails", s.vapour_trails},
                  {"light_shafts", int64_t(s.light_shafts)},
                  {"depth_of_field", s.depth_of_field},
                  {"rain", s.rain},
                  {"exhaust_haze", s.exhaust_haze},
                  {"water_spray", s.water_spray},
                  {"aircraft_water_wake", int64_t(s.aircraft_water_wake)},
                  {"aircraft_wake_height", int64_t(s.aircraft_wake_height)},
                  {"aircraft_wake_budget", int64_t(s.aircraft_wake_budget)},
                  {"spray_strength", int64_t(s.spray_strength)},
                  {"lens_water_density", int64_t(s.lens_water_density)},
                  {"hdr", s.hdr},
                  {"hdr_paper_white", int64_t(s.hdr_paper_white)},
                  {"hdr_peak", int64_t(s.hdr_peak)},
                  {"hdr_highlights", int64_t(s.hdr_highlights)},
                  {"modern_fog", s.modern_fog},
                  {"fast_clouds", s.fast_clouds},
                  {"rt_shadow_samples", int64_t(s.rt_shadow_samples)},
                  {"rt_cutout_geometry", s.rt_cutout_geometry},
                  {"coast_collect_interval", int64_t(s.coast_collect_interval)},
                  {"coastal_simulation", s.coastal_simulation},
                  {"coastal_spray", s.coastal_spray},
                  {"effects_distance", int64_t(s.effects_distance)},
                  {"effects_segments", int64_t(s.effects_segments)},
                  {"fog_distance", int64_t(s.fog_distance)},
                  {"horizon_haze", int64_t(s.horizon_haze)},
                  {"draw_distance", int64_t(s.draw_distance)},
                  {"rt_reflections", s.rt_reflections},
                  {"modern_water", s.modern_water},
                  {"water_wind", int64_t(s.water_wind)},
                  {"water_choppiness", int64_t(s.water_choppiness)},
                  {"water_foam", int64_t(s.water_foam)},
                  {"upscaler", s.upscaler},
                  {"upscaler_quality", s.upscaler_quality},
                  {"upscaler_sharpness", int64_t(s.upscaler_sharpness)},
                  {"frame_generation", s.frame_generation},
                  {"frame_generator", s.frame_generator},
                  {"low_latency", s.low_latency},
                  {"frame_limiter", s.frame_limiter},
                  {"vrr_cap", s.vrr_cap},
                  {"max_frame_latency", int64_t(s.max_frame_latency)},
                  {"timer_resolution", s.timer_resolution},
                  {"mmcss", s.mmcss},
                  {"high_priority", s.high_priority},
                  {"join_ip", s.join_ip},
                  {"game_path", s.game_path},
                  {"accepted_release", s.accepted_release},
                  {"audio_output", int64_t(s.audio_output)},
                  {"language", int64_t(s.language)}};
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    return t;
}

}  // namespace

// written beside the real file and renamed over it, so a crash mid save keeps the old settings
void Save() {
    std::filesystem::path tmp = File();
    tmp += ".tmp";
    std::ofstream f(tmp);
    // the player's own settings, also while the vanilla visuals stand in for them
    Settings own = Get();
    if (g_vanilla.load()) PutBackOwn(own);
    f << Table(own) << "\n";
    f.close();
    if (f) MoveFileExW(tmp.c_str(), File().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void LogSettings() {
    std::ostringstream text;
    text << Table(Get());
    std::istringstream lines(text.str());
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

Mode Desktop() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm))
        return {dm.dmPelsWidth, dm.dmPelsHeight};
    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

Mode Output() {
    const Settings& s = Get();
    if (s.width && s.height) return {s.width, s.height};
    return Desktop();
}

// Output for every frame: the desktop mode lookup reads the registry, so it runs again only when the resolution
// setting or the window's monitor changes
Mode CachedOutput() {
    struct Key {
        uint32_t width;
        uint32_t height;
        HMONITOR monitor;
        bool operator==(const Key&) const = default;
    };
    static std::mutex lock;
    static Key key{};
    static Mode mode{};
    const Settings& s = Get();
    Key now{s.width, s.height, MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY)};
    std::lock_guard<std::mutex> guard(lock);
    if (!(now == key) || !mode.height) {
        key = now;
        mode = Output();
    }
    return mode;
}

namespace {
// the window's own shape (its client area: what the frame is presented into), looked at again every 100 ms; the
// output mode's until the window is there. Asked per frame and per HUD quad, from any thread
float WindowAspect() {
    static std::atomic<float> aspect{0};
    static std::atomic<ULONGLONG> next{0};
    ULONGLONG now = GetTickCount64();
    if (now >= next.load(std::memory_order_relaxed) || aspect.load(std::memory_order_relaxed) <= 0) {
        next.store(now + 100, std::memory_order_relaxed);
        RECT r{};
        HWND w = static_cast<HWND>(Window());
        float a = 0;
        if (w && GetClientRect(w, &r) && r.right - r.left > 8 && r.bottom - r.top > 8 && !IsIconic(w))
            a = float(r.right - r.left) / float(r.bottom - r.top);
        if (a <= 0 && aspect.load(std::memory_order_relaxed) <= 0) {  // no window yet: the output mode
            Mode m = CachedOutput();
            if (m.width && m.height) a = float(m.width) / float(m.height);
        }
        if (a > 0) aspect.store(a, std::memory_order_relaxed);  // minimized keeps the last shape
    }
    float a = aspect.load(std::memory_order_relaxed);
    return a > 0 ? a : 4.0f / 3.0f;
}
}  // namespace

bool Widescreen() {
    if (Get().original_aspect) return false;
    return WindowAspect() >= 1.5f;  // 3:2 or wider
}

float PresentAspect() {
    if (Get().original_aspect) return 4.0f / 3.0f;
    return std::clamp(WindowAspect(), 0.2f, 8.0f);  // any shape: portrait, square, 16:10, 16:9, 21:9, 32:9 and past
}

namespace {
std::mutex g_note_lock;
std::string g_note;
constexpr wchar_t kRelaunchNote[] = L"XBE_RELAUNCH_NOTE";
}  // namespace

void PostNote(const std::string& text, bool relaunch) {
    if (relaunch) {
        std::wstring w(text.begin(), text.end());  // ASCII notes
        SetEnvironmentVariableW(kRelaunchNote, w.c_str());
        return;
    }
    std::lock_guard<std::mutex> guard(g_note_lock);
    g_note = text;
}

std::string TakeNote() {
    static std::once_flag handed;  // a note the previous instance left for this one
    std::call_once(handed, [] {
        wchar_t w[256];
        DWORD n = GetEnvironmentVariableW(kRelaunchNote, w, 256);
        if (n > 0 && n < 256) {
            SetEnvironmentVariableW(kRelaunchNote, nullptr);  // not handed on again by itself
            std::lock_guard<std::mutex> guard(g_note_lock);
            for (DWORD i = 0; i < n; i++) g_note += char(w[i]);
        }
    });
    std::lock_guard<std::mutex> guard(g_note_lock);
    return std::exchange(g_note, {});
}

float RenderScale(uint32_t guest_height) {
    float h = CachedOutput().height * (Get().render_percent / 100.0f);
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}

}  // namespace app
