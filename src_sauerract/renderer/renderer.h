#ifndef TESSELATE_RENDERER_H
#define TESSELATE_RENDERER_H

#include "../engine/engine.h"

namespace renderer
{
    extern float pbrroughnessscale, pbrspecularscale;

    void setlightingdriverdefaults(bool amd, bool nvidia, bool intel, bool mesa);
    void renderscenedirectshadows();
    void beginframe();
    void setupframe();
    void cleanupframe();
    bool debugview();
    void initworldlighting();
    void clearworldlighting();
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
