#ifndef SAUERRACT_LIGHTING_PROBES_H
#define SAUERRACT_LIGHTING_PROBES_H

struct vec;

namespace renderer::lighting
{
    struct OpaqueInputs;

    namespace probes
    {
        void beginview();
        bool active();
        bool fallbackenabled();
        bool loadsavedprobes();
        void resavesidecar();
        void update();
        void cleanup();
        constexpr int SIGNAL_UNIT = 28;
        void drawsignal(const OpaqueInputs &inputs, int samples);
        unsigned int rendermultisample(const OpaqueInputs &inputs, int samples);
        void drawdebug();
        void setavatar(const vec &position);
        void batch();
    }
}

#endif
