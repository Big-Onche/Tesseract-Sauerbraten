#ifndef SAUERRACT_LIGHTING_GI_H
#define SAUERRACT_LIGHTING_GI_H

namespace renderer
{
    namespace lighting
    {
        struct OpaqueInputs;
        struct LightStorage;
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
            void cleanup();
            Result render(const OpaqueInputs &inputs, int samples);
            void bindparams(const Result &result);
            void worlddebugchanged();
            void renderworlddebug(const LightStorage &storage);
            void renderskybake();
            void drawworlddebug(int width, int height);
        }
    }
}

#endif
