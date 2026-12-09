#ifndef SAUERRACT_LIGHTING_BAKING_WORLDDEBUG_H
#define SAUERRACT_LIGHTING_BAKING_WORLDDEBUG_H

namespace renderer
{
    namespace lighting
    {
        namespace baking
        {
            struct WorldReceiver
            {
                vec position, geometric, shading;
                unsigned revision = 0;
                bool selected = false;
            };

            extern WorldReceiver worldreceiver;
            extern int giworlddebug, giworldsignals, giworldstatic, giworldkernel, giworldseed, giworldsamples, giworldtarget;
            extern float giworldgain;
            extern bool worldreadrequested;

            void clearworldreceiver();
            void finishworldread();
            void readworldresult(unsigned fbo, unsigned submitted);
            void cleanupworldread();
        }
    }
}

#endif
