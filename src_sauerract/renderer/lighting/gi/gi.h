#ifndef SAUERRACT_LIGHTING_GI_H
#define SAUERRACT_LIGHTING_GI_H

namespace renderer
{
    namespace lighting
    {
        struct OpaqueInputs;
        struct LightStorage;
        namespace baking
        {
            enum BakeSignal : int;
            struct BakeEnvironment;
        }
        namespace gi
        {
            constexpr int SIGNAL_UNIT = 26;

            struct Result
            {
                unsigned int texture = 0;
                int debug = 0;
            };

            bool enabled();
            bool environmentimportance();
            void recordprogressiveprofile(unsigned int frame, double milliseconds, bool accumulation);
            void request(bool physical);
            void deactivate();
            void cleanup();
            Result render(const OpaqueInputs &inputs, int samples);
            void bindparams(const Result &result);
            void worlddebugchanged();
            void renderworlddebug(const LightStorage &storage);
            bool preparelightmapbakeshaders();
            void renderlightmapbaketrace(baking::BakeSignal signal, const baking::BakeEnvironment &key, const LightStorage &storage,
                                        bool sparse = false);
            const char *renderprobebaketrace(bool assisted, const LightStorage &storage);
            void releaselightmapbakeproposals();
            unsigned long long lightmapbakeproposalbytes();
            void drawworlddebug(int width, int height);
        }
    }
}

#endif
