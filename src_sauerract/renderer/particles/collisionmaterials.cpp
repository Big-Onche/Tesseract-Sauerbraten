#include "../../engine/engine.h"

#include <cmath>

namespace renderer
{
    namespace particles
    {
        unsigned int collisionsurfacedata(unsigned int surface)
        {
            if(!vslots.inrange(size_t(surface)) || !vslots[surface] || !vslots[surface]->slot) return ~0u;
            const VSlot &vslot = *vslots[surface];
            auto findresponse = [](const auto &params) -> const float *
            {
                loopv(params) if(params[i].name && !strcmp(params[i].name, "particlecollision")) return params[i].val;
                return NULL;
            };
            const float *response = findresponse(vslot.params);
            if(!response) response = findresponse(vslot.slot->params);
            if(!response && vslot.slot->shader) response = findresponse(vslot.slot->shader->defaultparams);
            if(!response || !std::isfinite(response[0]) || !std::isfinite(response[1])) return ~0u;
            return uint(clamp(response[0], 0.0f, 1.0f)*65534.0f + 0.5f) |
                   (uint(clamp(response[1], 0.0f, 1.0f)*65534.0f + 0.5f) << 16);
        }
    }
}
