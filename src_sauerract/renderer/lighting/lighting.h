#ifndef SAUERRACT_LIGHTING_H
#define SAUERRACT_LIGHTING_H

namespace renderer
{
    namespace lighting
    {
        // Borrowed G-buffer inputs. The renderer binds the shared HDR target and viewport.
        struct OpaqueInputs
        {
            unsigned int color, normal, depth;
            bool depthattached, packedstencil;
        };

        void maploaded();
        void mapunloaded();
        void beginview(int samples, bool preserve);
        bool physical();
        void shadeopaque(const OpaqueInputs &inputs);
        void cleanup();
    }
}

#endif
