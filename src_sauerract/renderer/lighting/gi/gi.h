#ifndef SAUERRACT_LIGHTING_GI_H
#define SAUERRACT_LIGHTING_GI_H

namespace renderer
{
    namespace lighting
    {
        struct LightStorage;
        namespace baking
        {
            enum BakeSignal : int;
            struct BakeEnvironment;
        }
        namespace gi
        {
            bool environmentimportance();
            void requestworlddebug(bool physical);
            void deactivate();
            void cleanup();
            void worlddebugchanged();
            void renderworlddebug(const LightStorage &storage);
            bool preparelightmapbakeshaders();
            void renderlightmapbaketrace(baking::BakeSignal signal, const baking::BakeEnvironment &key, const LightStorage &storage,
                                        bool sparse = false);
            const char *renderprobebaketrace(bool assisted, const LightStorage &storage, bool &pending);
            void releaselightmapbakeproposals();
            unsigned long long lightmapbakeproposalbytes();
            void drawworlddebug(int width, int height);
        }
    }
}

#endif
