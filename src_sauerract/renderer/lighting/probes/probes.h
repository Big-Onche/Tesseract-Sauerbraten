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
        bool loadsavedprobes();
        void resavesidecar();
        bool bakingactive();
        void update(bool lightsready);
        void cleanup();
        void layoutchanged();
        constexpr int SIGNAL_UNIT = 28;
        void drawsignal(const OpaqueInputs &inputs, int samples, bool world = false, bool atlas = false);
        unsigned int rendersignal(const OpaqueInputs &inputs, int samples, bool world, unsigned int atlas);
        void drawdebug();
        void setavatar(const vec &position);
        void batch();
    }
}

#endif
