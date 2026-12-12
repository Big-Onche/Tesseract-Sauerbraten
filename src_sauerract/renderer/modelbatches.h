#ifndef SAUERRACT_MODELBATCHES_H
#define SAUERRACT_MODELBATCHES_H

#include "../engine/engine.h"
#include "raytracing/raytracing.h"
#include "shadows/shadows.h"

namespace renderer::modelbatches
{
    // Model submission owns these batches. Raster shadow draws reuse them before the camera pass.
    struct batchedmodel
    {
        vec pos, center;
        float radius, yaw, pitch, roll, sizescale;
        vec4 colorscale;
        int anim, basetime, basetime2, flags, attached;
        union
        {
            int visible;
            int culled;
        };
        dynent *d;
        const extentity *mapentity;
        int next;
    };

    struct modelbatch
    {
        model *m;
        int flags, batched;
    };

    extern vector<batchedmodel> batchedmodels;
    extern vector<modelbatch> batches;
    extern vector<modelattach> modelattached;

    static inline void renderbatchedmodel(model *m, const batchedmodel &b, bool poseonly = false)
    {
        modelattach *a = NULL;
        if(b.attached>=0) a = &modelattached[b.attached];

        int anim = b.anim;
        if(shadowmapping > SM_REFLECT)
        {
            anim |= ANIM_NOSKIN;
        }
        else
        {
            if(b.flags&MDL_FULLBRIGHT) anim |= ANIM_FULLBRIGHT;
        }

        using namespace renderer::raytracing;
        const void *key = b.mapentity ? static_cast<const void *>(b.mapentity) : static_cast<const void *>(b.d);
        const bool capture = !shadowmapping && !(anim & ANIM_NORENDER) && beginpose(key, *m, b.mapentity != NULL);
        if(poseonly)
        {
            if(!capture) return;
            anim |= ANIM_NORENDER;
        }
        m->render(anim, b.basetime, b.basetime2, b.pos, b.yaw, b.pitch, b.roll, b.d, a, b.sizescale, b.colorscale);
        if(capture) endpose();
    }
}

#endif
