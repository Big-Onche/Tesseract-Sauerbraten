#include "../../engine/engine.h"
#include "particles.h"
#include <cmath>

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        struct LegacyType
        {
            const char *name, *fallback;
            uint8_t randommask;
        };

        static const LegacyType legacytypes[] =
        {
            { "blood", NULL, 0x7F },
            { "grass", "world collision", 0 },
            { "water", NULL, 0 },
            { "smoke", NULL, 0x1F << 2 },
            { "steam", NULL, 0x1F << 2 },
            { "flame", NULL, 0x61 },
            { "fireball1", NULL, 0 },
            { "fireball2", NULL, 0 },
            { "fireball3", NULL, 0 },
            { "streak", NULL, 0 },
            { "lightning", "tracked endpoints and animated segmented lightning", 0 },
            { "explosion", "specialized growing sphere and inside-camera pass", 0 },
            { "explosion_blue", "specialized growing sphere and inside-camera pass", 0 },
            { "spark", NULL, 0x1F << 2 },
            { "edit", NULL, 0x1F << 2 },
            { "snow", NULL, 0x7F },
            { "muzzle_flash1", "tracked muzzle position", 0 },
            { "muzzle_flash2", "tracked muzzle position", 0 },
            { "muzzle_flash3", "tracked muzzle position", 0 },
            { "hud_icon", NULL, 0 },
            { "hud_icon_grey", NULL, 0 },
            { "text", "dynamic world text", 0 },
            { "text_icon", "dynamic text and item icons", 0 },
            { "meter", "mutable progress and untextured meter geometry", 0 },
            { "meter_vs", "mutable progress and two-color meter geometry", 0 },
            { "haze_noise", NULL, 0 },
            { "haze_muzzle_flash", NULL, 0x03 },
            { "impact_spark", "surface collision and clipped spark geometry", 0 },
            { "impact_chip", "surface collision, bouncing fragment mesh and per-surface textures", 0 },
            { "impact_plume", "surface collision, expansion and wall clipping", 0 },
            { "impact_tinted_plume", "surface collision, expansion and wall clipping", 0 },
            { "lens_flare", "visibility queries, screen alignment and separate layer", 0 }
        };
        static_assert(sizeof(legacytypes) / sizeof(legacytypes[0]) == PART_LENS_FLARE + 1, "Missing legacy particle type");

        static unsigned long long legacyoverflow = 0;

        bool emitlegacy(int type, const vec &origin, const vec &direction, int fade, int color, float size, int gravity, int age, int icon,
                        physent *owner, bool trail, float opacity)
        {
            ProfileCPUTime cpu(CPU_LEGACY);
            if(!initialized() || type < 0 || type > PART_LENS_FLARE) return false;
            const Definitions &definitions = currentdefinitions();
            int id = definitions.legacy[type];
            if(id < 0 || !std::isfinite(size)) return false;
            const bool haze = type == PART_HAZE_NOISE || type == PART_HAZE_MUZZLE_FLASH;
            if(haze && !distortionenabled()) return true;
            if(emissionqueuefull())
            {
                ++legacyoverflow;
                return haze;
            }

            const LegacyType &legacy = legacytypes[type];
            int random = legacy.randommask ? rnd(128) & legacy.randommask : 0;
            if(type == PART_HUD_ICON || type == PART_HUD_ICON_GREY) random = icon;
            QueuedEmission request = {};
            loopi(3)
            {
                request.origin[i] = origin[i];
                request.direction[i] = direction[i];
            }
            if(haze)
            {
                float strength = clamp(color, 0, 100)*0.01f;
                loopi(3) request.color[i] = strength;
            }
            else
            {
                bvec tint = bvec::hexcolor(color);
                request.color[0] = tint.r / 255.0f;
                request.color[1] = tint.g / 255.0f;
                request.color[2] = tint.b / 255.0f;
            }
            request.gravity = float(gravity);
            request.angles[0] = opacity; // Legacy rotation comes from the atlas flags.
            request.size = size;
            request.age = age * 0.001f;
            request.lifetime = max(fade, 1) * 0.001f;
            request.material = definitions.emitters[id].material;
            request.flags = uint32_t(id | (type << 6) | (random << 13)) | LEGACY;
            request.padding[0] = uint32_t(lastmillis);
            request.padding[2] = trail && fade > 5 && trailsavailable() && definitions.emitters[id].gpu.trail ? 1u : 0u;
            if(legacy.randommask == 0x7F || legacy.randommask == (0x1F << 2)) request.flags |= ROTATE;
            if(type == PART_HAZE_MUZZLE_FLASH && owner) request.padding[1] = trackdistortionowner(owner, fade);
            if(fade <= 5) request.flags |= INSTANT;
            request.count = 1;
            return emit(request);
        }

        bool detail::setlegacymapping(Definitions &registry, const char *name, const char *emittername)
        {
            int emitter = finddefinition(registry.emitters, emittername);
            loopi(PART_LENS_FLARE + 1) if(!strcmp(name, legacytypes[i].name) && !legacytypes[i].fallback && emitter >= 0)
            {
                registry.legacy[i] = emitter;
                return true;
            }
            conoutf(CON_ERROR, "[GPU Particles] Invalid legacy mapping '%s' to '%s'", name, emittername);
            return false;
        }

        bool detail::validatelegacymappings(const Definitions &registry)
        {
            loopi(PART_LENS_FLARE + 1) if(!legacytypes[i].fallback && registry.legacy[i] < 0)
            {
                conoutf(CON_ERROR, "[GPU Particles] Missing legacy mapping for '%s'", legacytypes[i].name);
                return false;
            }
            return true;
        }

        unsigned long long detail::legacyfallbackcount()
        {
            return legacyoverflow;
        }

        void detail::listlegacyfallbacks()
        {
            const Definitions &definitions = currentdefinitions();
            loopi(PART_LENS_FLARE + 1)
            {
                if(legacytypes[i].fallback) conoutf(CON_INIT, "%s  %s", legacytypes[i].name, legacytypes[i].fallback);
                else if(definitions.legacy[i] < 0) conoutf(CON_INIT, "%s  missing GPU definition", legacytypes[i].name);
            }
            if(!initialized()) conoutf(CON_INIT, "[GPU Particles] GPU backend inactive. Legacy effects are rendered on the CPU.");
            else conoutf(CON_INIT, "[GPU Particles] Queue overflow drops migrated haze and routes other legacy requests to the CPU.");
        }
    }
}
