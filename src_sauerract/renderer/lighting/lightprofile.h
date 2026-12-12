#ifndef SAUERRACT_LIGHTPROFILE_H
#define SAUERRACT_LIGHTPROFILE_H

#include "../../engine/engine.h"

namespace lightdebug
{
    enum
    {
        COLLECT, PACK, BATCH, SHADOWATLAS, LOCALSHADOWS, SUNSHADOWS, SHADOWFILTER, LIGHTS, RADIANCE,
        SM_BATCH, SM_RENDERMESH, SM_MODELS,
        SM_TRANSPARENTSETUP, SM_TRANSPARENTCLEAR, SM_TRANSPARENT, SM_TRANSPARENTCLEANUP, SM_CLEARBATCH, SM_FLUSH,
        ATLAS_SUN, ATLAS_PACK, ATLAS_LOCAL, ATLAS_FILTER, ATLAS_BATCH, NUMTIMERS
    };
    extern double elapsed[NUMTIMERS];
    extern int debuglights;

    // CPU wall time includes driver calls, without forcing GPU synchronization.
    struct scope
    {
        int id;
        Uint64 start;

        scope(int id) : id(id), start(!drawtex && (id < SM_BATCH ? debuglights > 0 :
            (id < ATLAS_SUN ? debuglights == 2 : debuglights == 3)) ? SDL_GetPerformanceCounter() : 0)
        {
        }

        ~scope()
        {
            if(start) elapsed[id] += double(SDL_GetPerformanceCounter() - start) * 1000.0 / double(SDL_GetPerformanceFrequency());
        }
    };
}

#endif
