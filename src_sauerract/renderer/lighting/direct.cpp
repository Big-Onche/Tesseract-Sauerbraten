#include "../../engine/engine.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "lighting.h"

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            struct ScopedLightBindings
            {
                GLint generic;
                struct Binding
                {
                    GLint name;
                    GLint64 offset, size;
                } previous[3] = {};

                explicit ScopedLightBindings(const LightStorage &storage)
                {
                    const GLuint buffers[] = { storage.staticbuffer, storage.dynamicbuffer, storage.localgrid };
                    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                    loopi(3)
                    {
                        const GLuint index = STATIC_LIGHT_BINDING + i;
                        Binding &binding = previous[i];
                        glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &binding.name);
                        if(binding.name)
                        {
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &binding.offset);
                            glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &binding.size);
                        }
                        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, buffers[i]);
                    }
                }

                ~ScopedLightBindings()
                {
                    loopi(3)
                    {
                        const GLuint index = STATIC_LIGHT_BINDING + i;
                        const Binding &binding = previous[i];
                        if(binding.size)
                            glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, GLuint(binding.name), GLintptr(binding.offset),
                                               GLsizeiptr(binding.size));
                        else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, GLuint(binding.name));
                    }
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
                }
            };
        }

        Shader *loaddirectshader(const DirectLayout &layout)
        {
            if(glslversion < 430 || !lightstoragesupported() || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64i_v_)
            {
                conoutf(CON_WARN, "Physical lighting requires OpenGL 4.3 shader storage. Using Legacy lighting.");
                return NULL;
            }
            GLint blocks, units;
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &blocks);
            glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
            if(hwtexunits < 5 || units < 6 || blocks < 4 || (layout.mode != SINGLE && !hasTMS) ||
               (layout.mode == MASKED_SAMPLES && !glSampleMaski_))
            {
                conoutf(CON_WARN, "Physical lighting is unavailable for this GPU or MSAA layout. Using Legacy lighting.");
                return NULL;
            }

            defformatstring(name, "physicallighting_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal));
            Shader *shader = generateshader(name, "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d 0 0 0 0 0 0 0",
                                            name, layout.mode, int(layout.packednormal));
            if(shader && shader != nullshader) return shader;
            conoutf(CON_WARN, "Physical lighting shader failed to load. Using Legacy lighting.");
            return NULL;
        }

        void shadedirect(const OpaqueInputs &inputs, Shader &shader, const DirectLayout &layout, int samplecount,
                         const VisibilityShader &visibilityshader)
        {
            const GLenum target = samplecount ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const GLuint reflections = raytracing::reflectiontexture();

            const LightStorage storage = lightstorage();
            const ScopedLightBindings bindings(storage);
            const bool fullbrightview = editmode && fullbright;
            const bool sunactive = storage.sunactive && !fullbrightview;
            const bool pointactive = storage.pointactive && !fullbrightview;
            const VisibilityBindings visibility(visibilityshader);
            const bool samplesun = sunactive && visibility.shader && !visibility.mode && !visibility.sundebug;
            const bool normallighting = !visibility.mode && !visibility.sundebug && !visibility.localdebug;
            const bool samplepoint = pointactive && normallighting;
            const bool samplespot = storage.spotactive && !fullbrightview && normallighting;
            const bool samplearea = storage.areaactive && !fullbrightview && normallighting;
            Shader *debugsky = lightingskydebug && (!skytracedebug() || !visibility.shader) ? loadskydebugshader(layout) : nullptr;
            if(debugsky == nullshader) debugsky = nullptr;
            const int localmode = abs(visibility.localdebug)%20;
            const bool samplingview = lightingsamplingdebug && !visibility.mode && !visibilityshader.skydebug && localmode != 1 && localmode != 2;
            const bool usevisibility = visibility.shader && !samplingview && !debugsky;
            const bool evaluatesky = skyactive() && (debugsky || (normallighting && !samplingview));
            const SkyBindings sky(evaluatesky, usevisibility ? visibilityshader.skyunit : 5, debugsky || visibilityshader.skydebug);
            profiling::Pass pass = profiling::PHYSICAL_LIGHTING;
            if(samplearea) pass = samplepoint || samplespot || samplesun ? profiling::PHYSICAL_AREA_LOCAL_DIRECT : profiling::PHYSICAL_AREA_DIRECT;
            else if(samplespot) pass = samplepoint ? profiling::PHYSICAL_LOCAL_DIRECT : profiling::PHYSICAL_SPOT_DIRECT;
            else if(samplepoint) pass = profiling::PHYSICAL_POINT_DIRECT;
            else if(samplesun) pass = profiling::PHYSICAL_SUN_DIRECT;
            profiling::Scope timer(pass);
            profiling::Scope skytimer(profiling::PHYSICAL_SKY_OPAQUE, evaluatesky);

            // A depth texture cannot be sampled while attached to the draw framebuffer.
            if(inputs.depthattached)
            {
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, 0, 0);
                if(inputs.packedstencil) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, target, 0, 0);
            }

            glActiveTexture_(GL_TEXTURE0);
            glBindTexture(target, inputs.color);
            glActiveTexture_(GL_TEXTURE1);
            glBindTexture(target, inputs.normal);
            if(inputs.shadowoffset && visibility.shader && !visibility.mode)
            {
                glActiveTexture_(GL_TEXTURE2);
                glBindTexture(target, inputs.shadowoffset);
            }
            glActiveTexture_(GL_TEXTURE3);
            glBindTexture(target, inputs.depth);
            if(reflections)
            {
                glActiveTexture_(GL_TEXTURE4);
                glBindTexture(GL_TEXTURE_2D, reflections);
            }
            glActiveTexture_(GL_TEXTURE0);

            glDisable(GL_DEPTH_TEST);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glEnable(GL_BLEND);
            Shader &program = debugsky ? *debugsky : usevisibility ? *visibility.shader : shader;
            const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
            program.set();
            LOCALPARAMI(physicalLightCounts, fullbrightview ? 0 : storage.staticcount, fullbrightview ? 0 : storage.dynamiccount);
            LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE);
            if(usevisibility) LOCALPARAMI(physicalSunSlot, sunactive ? storage.sunslot : -1);
            LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
            LOCALPARAMI(physicalReflections, reflections ? 1 : 0);
            LOCALPARAMI(physicalFullbright, fullbrightview);
            bindsamplingparams();
            if(usevisibility) visibility.bind();
            if(usevisibility && evaluatesky)
            {
                vec lo, hi;
                raytracing::scenebounds(lo, hi);
                LOCALPARAM(physicalSceneMin, lo);
                LOCALPARAM(physicalSceneMax, hi);
            }
            if(debugsky || normallighting) sky.bind();
            if(layout.mode == RESOLVE) LOCALPARAMI(physicalSamples, samplecount);
            {
                profiling::Scope anyhittimer(profiling::PHYSICAL_VISIBILITY_ANY, usevisibility && visibility.mode == 1);
                profiling::Scope closesttimer(profiling::PHYSICAL_VISIBILITY_CLOSEST, usevisibility && visibility.mode == 2);
                if(layout.mode == MASKED_SAMPLES)
                {
                    glEnable(GL_SAMPLE_MASK);
                    loopi(samplecount)
                    {
                        glSampleMaski_(0, 1u << i);
                        LOCALPARAMI(physicalSample, i);
                        screenquad();
                    }
                    glSampleMaski_(0, ~0u);
                    glDisable(GL_SAMPLE_MASK);
                }
                else screenquad();
            }
            if(firstdraw) endshaderfirstdraw(program, firstdraw);
            glDisable(GL_BLEND);
            glEnable(GL_DEPTH_TEST);

            if(inputs.depthattached)
            {
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, inputs.depth, 0);
                if(inputs.packedstencil) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, target, inputs.depth, 0);
            }
        }
    }
}
