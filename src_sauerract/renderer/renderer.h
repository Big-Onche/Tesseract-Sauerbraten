#ifndef TESSELATE_RENDERER_H
#define TESSELATE_RENDERER_H

#include "engine.h"

namespace renderer
{
    extern float pbrroughnessscale, pbrspecularscale;

    void renderscenedirectshadows();
    void updatetracedscene();
    bool reflectionshadowatlasrect();
    unsigned int bindreflectionshadowinputs(int shadowunit, int &cascades, bool direct);

    struct ReflectionShadowUniforms
    {
        GLint matrix, transform, offset, depth, atlasscale;
    };

    void uploadreflectionshadowuniforms(const ReflectionShadowUniforms &uniforms, int cascades);

    bool processhdr(GLuint hdrtex, int width, int height, GLuint outfbo, int aatype);
    void cleanup();
}

#endif
