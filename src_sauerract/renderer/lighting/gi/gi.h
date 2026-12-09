#ifndef SAUERRACT_LIGHTING_GI_H
#define SAUERRACT_LIGHTING_GI_H

namespace renderer
{
    namespace lighting
    {
        struct OpaqueInputs;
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
            void recordtraceprofile(unsigned int frame, double milliseconds);
            void request(bool physical);
            void cleanup();
            Result render(const OpaqueInputs &inputs, int samples);
            void bindparams(const Result &result);
        }
    }
}

#endif
