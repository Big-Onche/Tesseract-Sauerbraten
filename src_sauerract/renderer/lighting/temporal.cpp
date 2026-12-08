#include "../../engine/engine.h"
#include "../profiler.h"
#include "../renderer.h"
#include "lighting.h"

extern int tqaa;

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            enum { DIRECT_HISTORY, SKY_HISTORY, DEPTH_HISTORY, HISTORY_COUNT };
            const GLenum attachments[HISTORY_COUNT] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
            GLuint history[HISTORY_COUNT][2], historyfbos[2];
            int width, height, side, valid, configured, failed;
            vec previouscamera;
            matrix4 previousprojection, previousworld;

            struct HistoryLayout
            {
                int samples, depthformat, antialiasing;
                const Shader *visibility;
                bool offset;
                float nearclip, farclip, roughness, specular;

                bool operator==(const HistoryLayout &other) const
                {
                    return samples == other.samples && depthformat == other.depthformat && antialiasing == other.antialiasing &&
                           visibility == other.visibility && offset == other.offset &&
                           nearclip == other.nearclip && farclip == other.farclip && roughness == other.roughness && specular == other.specular;
                }
            } previouslayout;

            void releasehistoryfbos()
            {
                if(historyfbos[0] || historyfbos[1]) glDeleteFramebuffers_(2, historyfbos);
                historyfbos[0] = historyfbos[1] = 0;
                configured = 0;
            }

            void releaseradiance(int index)
            {
                releasehistoryfbos();
                glDeleteTextures(2, history[index]);
                history[index][0] = history[index][1] = 0;
            }

            void allocatetextures(int index, GLenum format, GLenum channels)
            {
                glGenTextures(2, history[index]);
                for(GLuint texture : history[index])
                {
                    if(!texture) continue;
                    glBindTexture(GL_TEXTURE_RECTANGLE, texture);
                    glTexImage2D(GL_TEXTURE_RECTANGLE, 0, format, width, height, 0, channels, GL_FLOAT, nullptr);
                    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                }
            }

            bool setuphistory(int signals, GLint previousfbo)
            {
                if(configured == signals) return true;
                releasehistoryfbos();
                GLint previoustexture;
                glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
                GLenum buffers[HISTORY_COUNT];
                bool complete = true;
                loopi(HISTORY_COUNT)
                {
                    if(i != DEPTH_HISTORY && (signals & (1 << i)) == 0)
                    {
                        buffers[i] = GL_NONE;
                        continue;
                    }
                    buffers[i] = attachments[i];
                    if(!history[i][0])
                        allocatetextures(i, i == DEPTH_HISTORY ? GL_R32F : GL_RGBA32F, i == DEPTH_HISTORY ? GL_RED : GL_RGBA);
                    complete &= history[i][0] && history[i][1];
                }
                glBindTexture(GL_TEXTURE_RECTANGLE, previoustexture);
                if(!complete) return false;

                glGenFramebuffers_(2, historyfbos);
                for(int target = 0; target < 2; ++target)
                {
                    if(!historyfbos[target])
                    {
                        complete = false;
                        break;
                    }
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, historyfbos[target]);
                    loopi(HISTORY_COUNT)
                    {
                        if(buffers[i] != GL_NONE)
                            glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachments[i], GL_TEXTURE_RECTANGLE, history[i][target], 0);
                    }
                    glDrawBuffers_(HISTORY_COUNT, buffers);
                    complete &= glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                }
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
                if(complete) configured = signals;
                return complete;
            }

            struct PreviousTextures
            {
                GLint textures[HISTORY_COUNT], samplers[HISTORY_COUNT];

                PreviousTextures()
                {
                    loopi(HISTORY_COUNT)
                    {
                        glActiveTexture_(GL_TEXTURE8 + i);
                        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &textures[i]);
                        glGetIntegeri_v_(GL_SAMPLER_BINDING, 8 + i, &samplers[i]);
                        glBindSampler_(8 + i, 0);
                        const bool readable = i == DEPTH_HISTORY ? valid != 0 : (valid & (1 << i)) != 0;
                        glBindTexture(GL_TEXTURE_RECTANGLE, readable ? history[i][side ^ 1] : 0);
                    }
                    glActiveTexture_(GL_TEXTURE0);
                }

                ~PreviousTextures()
                {
                    loopi(HISTORY_COUNT)
                    {
                        glActiveTexture_(GL_TEXTURE8 + i);
                        glBindTexture(GL_TEXTURE_RECTANGLE, textures[i]);
                        glBindSampler_(8 + i, samplers[i]);
                    }
                    glActiveTexture_(GL_TEXTURE0);
                }
            };
        }

        void invalidatelightinghistory(int signals)
        {
            valid &= ~signals;
        }

        void cleanuptemporal()
        {
            releasehistoryfbos();
            loopi(HISTORY_COUNT) if(history[i][0] || history[i][1])
            {
                glDeleteTextures(2, history[i]);
                history[i][0] = history[i][1] = 0;
            }
            width = height = side = valid = failed = 0;
        }

        VARFP(lightingtemporal, 0, 1, 1, {
            invalidatelightinghistory(TEMPORAL_DIRECT);
            if(!lightingtemporal && (history[DIRECT_HISTORY][0] || history[DIRECT_HISTORY][1])) releaseradiance(DIRECT_HISTORY);
            failed = 0;
        });
        VARFP(skylightingtemporal, 0, 1, 1, {
            invalidatelightinghistory(TEMPORAL_SKY);
            if(!skylightingtemporal && (history[SKY_HISTORY][0] || history[SKY_HISTORY][1])) releaseradiance(SKY_HISTORY);
            failed = 0;
        });
        VARFP(lightingtemporalframes, 1, 32, 255, invalidatelightinghistory(TEMPORAL_DIRECT));
        VARFP(skylightingtemporalframes, 1, 64, 255, invalidatelightinghistory(TEMPORAL_SKY));
        extern int lightingsky;

        int temporalrequests()
        {
            if((width && (width != vieww || height != viewh)) || (!lightingtemporal && !skylightingtemporal))
                cleanuptemporal();
            if(editmode && fullbright) return 0;
            return (lightingtemporal ? TEMPORAL_DIRECT : 0) | (skylightingtemporal && lightingsky && skyactive() ? TEMPORAL_SKY : 0);
        }

        Shader *loadtemporalshader(const DirectLayout &layout)
        {
            const int mode = layout.mode == SINGLE ? 0 : layout.mode == RESOLVE ? 1 : 2;
            defformatstring(name, "physicallighting_temporal_%d_%d", mode, layout.depthformat);
            Shader *shader = generateshader(name, "exec sauerract/config/glsl/lighting/temporal.cfg; physicallighttemporalshader %s %d", name, mode);
            return shader != nullshader ? shader : nullptr;
        }

        TemporalOutput reconstructlighting(Shader &program, int samples, int signals, const Shader *visibility, bool offsetreceiver)
        {
            if(width != vieww || height != viewh)
            {
                cleanuptemporal();
                width = vieww;
                height = viewh;
            }
            if(failed == signals || width <= 0 || height <= 0)
            {
                invalidatelightinghistory();
                return {};
            }
            const HistoryLayout current = { samples, gdepthformat, tqaa, visibility, offsetreceiver,
                                            nearplane, float(farplane), pbrroughnessscale, pbrspecularscale };
            if(!(current == previouslayout) || (valid && camera1->o.dist(previouscamera) > 64.0f)) invalidatelightinghistory();
            valid &= signals;

            GLint previousfbo;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
            if(!setuphistory(signals, previousfbo))
            {
                cleanuptemporal();
                width = vieww;
                height = viewh;
                failed = signals;
                conoutf(CON_WARN, "Physical lighting could not allocate temporal history. Using raw signals.");
                return {};
            }

            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, historyfbos[side]);
            const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
            {
                const PreviousTextures textures;
                profiling::Scope timer(profiling::PHYSICAL_TEMPORAL);
                program.set();
                LOCALPARAMI(physicalTemporalSettings, signals, valid, lightingtemporalframes, skylightingtemporalframes);
                LOCALPARAMI(physicalTemporalSamples, samples);
                LOCALPARAM(physicalCurrentWorld, linearworldmatrix);
                if(valid)
                {
                    LOCALPARAM(physicalPreviousProjection, previousprojection);
                    LOCALPARAM(physicalPreviousWorld, previousworld);
                }
                screenquad();
            }
            if(firstdraw) endshaderfirstdraw(program, firstdraw);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
            const TemporalOutput output = { signals & TEMPORAL_DIRECT ? history[DIRECT_HISTORY][side] : 0,
                                            signals & TEMPORAL_SKY ? history[SKY_HISTORY][side] : 0 };
            previouscamera = camera1->o;
            previousprojection = camprojmatrix;
            previousworld = linearworldmatrix;
            previouslayout = current;
            valid = signals;
            side ^= 1;
            return output;
        }
    }
}
