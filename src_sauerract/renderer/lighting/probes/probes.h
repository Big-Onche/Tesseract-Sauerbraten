#ifndef SAUERRACT_LIGHTING_PROBES_H
#define SAUERRACT_LIGHTING_PROBES_H

struct vec;
struct stream;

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
        bool bakerunning();
        void startbake(bool staged);
        bool bakeready();
        const char *bakeerror();
        void cancelbake();
        void publishbake();
        bool canwritebake(unsigned long long revision);
        unsigned int writebake(stream &file, unsigned long long revision, unsigned long long key);
        bool loadembeddedbake(stream &file, unsigned int bytes);
        const char *hudstatus(char *line, int length, bool waiting);
        void markdirty();
        void update(bool lightsready, bool requestedlights);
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
