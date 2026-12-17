#pragma once
#include <algorithm>
#include <cstdint>
#include <cmath>
namespace gpu::effects_budget {
// Render-thread only. Manual settings are ceilings for quality; never saved over user settings.
inline unsigned tier = 0, preset = 0;
inline unsigned Tier() { return std::max(tier,preset); }
inline unsigned high = 0, low = 0;
inline void Update(bool enabled, bool valid, float ms, float target) {
    if (!enabled) { tier=high=low=0; return; }
    if (!valid || !std::isfinite(ms) || ms<=0 || target<=0) { high=low=0; return; }
    if (ms>target*1.15f) { ++high; low=0; }
    else if (ms<target*0.75f) { ++low; high=0; }
    else high=low=0;
    // Caller samples every 120 presents; slow recovery avoids constant quality changes.
    if (high>=2) { tier=std::min(tier+1,2u); high=low=0; }
    if (low>=4) { if(tier) --tier; high=low=0; }
}
inline uint32_t Divisor(uint32_t manual) { return std::clamp(std::max(manual, 2u+Tier()),2u,4u); }
inline uint32_t Mist(uint32_t manual) { return std::min(manual, Tier()==2?12u:Tier()==1?20u:32u); }
inline uint32_t Lights(uint32_t manual) { return std::min(manual, Tier()==2?16u:Tier()==1?24u:48u); }
inline uint32_t ShadowRays(uint32_t manual) { return std::min(manual, Tier()==2?1u:Tier()==1?2u:4u); }
inline uint32_t Reflections(uint32_t manual) { return std::min(manual,2u-Tier()); }
inline uint32_t Rate(uint32_t manual, bool coastal) {
    if(!Tier()) return manual;
    const uint32_t limit=coastal?(Tier()==2?20u:30u):(Tier()==2?30u:45u);
    return manual?std::min(manual,limit):limit;
}
}
