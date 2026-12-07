#include "../../engine/engine.h"
#include "../hdr.h"
#include "../renderer.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"

extern int tqaaframe;

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            enum SampleMode { SINGLE, RESOLVE, MASKED_SAMPLES, PER_SAMPLE };

            struct Layout
            {
                SampleMode mode;
                int depthformat;
                bool packednormal;

                bool operator==(const Layout &other) const
                {
                    return mode == other.mode && depthformat == other.depthformat && packednormal == other.packednormal;
                }
            };

            bool mapready, requested, active;
            int samplecount;
            Layout layout;
            Shader *placeholder;

            Shader *loadplaceholder(const Layout &config)
            {
                if(glslversion < 140 || hwtexunits < 5 || (config.mode != SINGLE && !hasTMS) ||
                   (config.mode == MASKED_SAMPLES && !glSampleMaski_))
                {
                    conoutf(CON_WARN, "Physical lighting is unavailable for this GPU or MSAA layout. Using Legacy lighting.");
                    return NULL;
                }
                if(!lightstoragesupported())
                {
                    conoutf(CON_WARN, "Physical lighting requires OpenGL 4.3 shader storage in fragment and compute shaders. Using Legacy lighting.");
                    return NULL;
                }

                defformatstring(name, "physicallighting_%d_%d_%d", config.mode, config.depthformat, int(config.packednormal));
                Shader *shader = generateshader(name, "exec sauerract/config/glsl/lighting/lights.cfg; "
                                                "exec sauerract/config/glsl/lighting/common.cfg; physicallightshader %s %d %d",
                                                name, config.mode, int(config.packednormal));
                if(shader && shader != nullshader) return shader;
                conoutf(CON_WARN, "Physical lighting shader failed to load. Using Legacy lighting.");
                return NULL;
            }

            void selectphysical(bool enabled)
            {
                if(enabled == active) return;
                active = enabled;
                if(!enabled) releaselightstorage();
                // Both histories contain contributions from the previously selected backend.
                tqaaframe = 0;
                reseteyeadaptation();
            }
        }

        VARFP(lighting, 0, 0, 1, { if(!lighting) { requested = false; selectphysical(false); } });

        void maploaded()
        {
            mapready = true;
        }

        void mapunloaded()
        {
            mapready = false;
            selectphysical(false);
            clearmaplights();
        }

        void beginview(int samples, bool preserve)
        {
            if(!lighting || !mapready)
            {
                requested = false;
                selectphysical(false);
                return;
            }

            const Layout next = { !samples ? SINGLE : !preserve ? RESOLVE : hasMSS ? PER_SAMPLE : MASKED_SAMPLES,
                                  gdepthformat, usepacknorm() };
            if(!requested || !(layout == next))
            {
                layout = next;
                placeholder = loadplaceholder(layout);
            }
            requested = true;
            samplecount = samples;
            selectphysical(placeholder != NULL);
        }

        bool physical()
        {
            return active && !drawtex;
        }

        void updatelights()
        {
            if(!physical() || synclightstorage()) return;
            placeholder = NULL;
            selectphysical(false);
        }

        void shadeopaque(const OpaqueInputs &inputs)
        {
            profiling::Scope timer(profiling::PHYSICAL_LIGHTING);
            const GLenum target = samplecount ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            const GLuint reflections = raytracing::reflectiontexture();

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
            placeholder->set();
            LOCALPARAMF(placeholderScale, 2.0f*ldrscale, pbrspecularscale);
            LOCALPARAMI(placeholderReflections, reflections ? 1 : 0);
            if(layout.mode == RESOLVE) LOCALPARAMI(placeholderSamples, samplecount);
            if(layout.mode == MASKED_SAMPLES)
            {
                glEnable(GL_SAMPLE_MASK);
                loopi(samplecount)
                {
                    glSampleMaski_(0, 1u << i);
                    LOCALPARAMI(placeholderSample, i);
                    screenquad();
                }
                glSampleMaski_(0, ~0u);
                glDisable(GL_SAMPLE_MASK);
            }
            else screenquad();
            glDisable(GL_BLEND);
            glEnable(GL_DEPTH_TEST);

            if(inputs.depthattached)
            {
                glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, inputs.depth, 0);
                if(inputs.packedstencil) glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, target, inputs.depth, 0);
            }
        }

        void cleanup()
        {
            // Standard shader programs are destroyed by the renderer's shader manager.
            placeholder = NULL;
            requested = false;
            selectphysical(false);
        }
    }
}
