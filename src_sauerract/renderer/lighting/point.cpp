#include "../../engine/engine.h"
#include "lighting.h"

#include <vector>

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingpoint, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        FVARFP(lightingpointemissionradius, 0, 0, 4096, maplightschanged());
        VAR(lightingpointdebug, 0, 0, 9);

        bool mappoint(const extentity &light)
        {
            return light.type == ET_LIGHT && (!light.attached || light.attached->type != ET_SPOTLIGHT) &&
                   (light.emitter.type == LIGHT_POINT || light.emitter.type == LIGHT_SPHERE);
        }

        float pointemissionradius(const extentity &light)
        {
            const float radius = light.emitter.type == LIGHT_SPHERE ? light.emitter.radius : lightingpointemissionradius;
            return radius > 0 ? max(radius, 1e-6f) : 0;
        }

        namespace
        {
            struct LightRect
            {
                int x1, y1, x2, y2, slot;
            };

            GLuint gridbuffer;
            size_t gridcapacity;
            std::vector<LightRect> bounds;
            std::vector<int> grid, cursors;

            void appendbounds(const GPULight *lights, int count, int first, LightStorage &storage)
            {
                loopi(count)
                {
                    const GPULight &light = lights[i];
                    const uint32_t flags = light.metadata[2];
                    const uint32_t type = light.metadata[1];
                    if(!(flags & ENABLED) || (flags & SECONDARY) || type == SUN || type == SKY) continue;
                    const bool point = (flags & POINT_RT) != 0;
                    const bool spot = (flags & SPOT_RT) != 0;
                    const bool area = (flags & AREA_RT) != 0;
                    if((point && !lightingpoint) || (spot && !lightingspot) || (area && !point && !lightingarea)) continue;
                    const bool emitterbounds = (point && lightingpointdebug == 2) || (spot && lightingspotdebug == 2);
                    float radius = emitterbounds ? max(light.shapeInner[0], light.positionRange[3]) : light.positionRange[3];
                    if(area && lightingareadebug == 2)
                        radius = max(radius, point ? light.shapeInner[0] : light.directionOuter[3]);
                    if(radius <= 0) continue;
                    vec center(light.positionRange[0], light.positionRange[1], light.positionRange[2]);
                    if(spot && lightingspotdebug != 1 && lightingspotdebug != 2) tightenspotbounds(light, center, radius);
                    float sx1, sy1, sx2, sy2, sz1, sz2;
                    if(!calcspherescissor(center, radius, sx1, sy1, sx2, sy2, sz1, sz2)) continue;

                    // Allow for projection rounding at the bounds and for samples near a pixel edge.
                    const int x1 = max(0, int(floorf((sx1*0.5f + 0.5f)*vieww)) - 1);
                    const int y1 = max(0, int(floorf((sy1*0.5f + 0.5f)*viewh)) - 1);
                    const int x2 = min(vieww - 1, int(ceilf((sx2*0.5f + 0.5f)*vieww)));
                    const int y2 = min(viewh - 1, int(ceilf((sy2*0.5f + 0.5f)*viewh)));
                    if(x1 > x2 || y1 > y2) continue;
                    bounds.push_back({ x1/LOCAL_LIGHT_TILE_SIZE, y1/LOCAL_LIGHT_TILE_SIZE, x2/LOCAL_LIGHT_TILE_SIZE,
                                       y2/LOCAL_LIGHT_TILE_SIZE, first + i });
                    storage.pointactive |= point && !(area && lightingarea);
                    storage.spotactive |= spot;
                    storage.areaactive |= area && lightingarea;
                }
            }
        }

        bool buildlocalgrid(const GPULight *statics, int staticcount, const GPULight *dynamics, int dynamiccount, LightStorage &storage)
        {
            if(!gridcapacity)
            {
                GLint64 bytes = 0;
                glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &bytes);
                gridcapacity = size_t(min(bytes, GLint64(INT_MAX)))/sizeof(int);
            }
            const int width = (vieww + LOCAL_LIGHT_TILE_SIZE - 1)/LOCAL_LIGHT_TILE_SIZE;
            const int height = (viewh + LOCAL_LIGHT_TILE_SIZE - 1)/LOCAL_LIGHT_TILE_SIZE;
            const int cells = width*height;
            if(cells <= 0 || size_t(cells) >= gridcapacity) return false;

            bounds.clear();
            storage.pointactive = storage.spotactive = storage.areaactive = false;
            appendbounds(statics, staticcount, 0, storage);
            appendbounds(dynamics, dynamiccount, staticcount, storage);

            // Each tile stores one interval in the packed index list. Depth stays a per-receiver test.
            grid.assign(cells + 1, 0);
            for(const LightRect &rect : bounds)
                for(int y = rect.y1; y <= rect.y2; ++y)
                    for(int x = rect.x1; x <= rect.x2; ++x) ++grid[y*width + x + 1];
            size_t end = cells + 1;
            loopi(cells + 1)
            {
                end += grid[i];
                if(end > gridcapacity) return false;
                grid[i] = int(end);
            }
            cursors.assign(grid.begin(), grid.end() - 1);
            grid.resize(end);
            for(const LightRect &rect : bounds)
                for(int y = rect.y1; y <= rect.y2; ++y)
                    for(int x = rect.x1; x <= rect.x2; ++x) grid[cursors[y*width + x]++] = rect.slot;

            if(!gridbuffer) glGenBuffers_(1, &gridbuffer);
            if(!gridbuffer) return false;
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, gridbuffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(grid.size()*sizeof(int)), grid.data(), GL_STREAM_DRAW);
            if(glGetError() != GL_NO_ERROR) return false;
            storage.localgrid = gridbuffer;
            storage.gridwidth = width;
            return true;
        }

        void releaselocalgrid()
        {
            if(gridbuffer) glDeleteBuffers_(1, &gridbuffer);
            gridbuffer = 0;
            gridcapacity = 0;
        }
    }
}
