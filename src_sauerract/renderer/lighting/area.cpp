#include "../../engine/engine.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingarea, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        VAR(lightingareadebug, 0, 0, 11);

        bool maparea(const extentity &light)
        {
            if(light.type != ET_LIGHT || mapspot(light)) return false;
            const lightshape &shape = light.emitter;
            return (shape.type == LIGHT_DISK && shape.radius > 0) ||
                   (shape.type == LIGHT_RECTANGLE && shape.width > 0 && shape.height > 0);
        }

        void setareashape(GPULight &light, const lightshape &shape)
        {
            const bool disk = light.metadata[1] == DISK;
            const float width = max(disk ? shape.radius : shape.width, 1e-6f);
            const float height = disk ? 0 : max(shape.height, 1e-6f);
            const quat rotation = quat(vec(0, 0, 1), shape.yaw*RAD).mul(quat(vec(0, 1, 0), shape.pitch*RAD))
                                                                  .mul(quat(vec(1, 0, 0), shape.roll*RAD));
            const vec normal = rotation.rotate(vec(0, 0, 1));
            light.directionOuter[0] = normal.x;
            light.directionOuter[1] = normal.y;
            light.directionOuter[2] = normal.z;
            light.directionOuter[3] = disk ? width : 0.5f*sqrtf(width*width + height*height);
            light.orientation[0] = rotation.x;
            light.orientation[1] = rotation.y;
            light.orientation[2] = rotation.z;
            light.orientation[3] = rotation.w;
            light.shapeInner[0] = width;
            light.shapeInner[1] = height;
            light.shapeInner[3] = 1.0f/(disk ? PI*width*width : width*height);
            if(shape.twosided) light.metadata[2] |= TWO_SIDED;
        }
    }
}
