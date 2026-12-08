#include "../../engine/engine.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "lighting.h"

#include <algorithm>
#include <vector>

extern int tqaa;

namespace renderer
{
    namespace lighting
    {
        namespace
        {
            enum { DIRECT_HISTORY, SKY_HISTORY, GEOMETRY_HISTORY, HISTORY_COUNT, CHANGE_BINDING = 6 };
            const GLenum attachments[HISTORY_COUNT] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2 };
            GLuint history[HISTORY_COUNT][2], historyfbos[2];
            int width, height, side, valid, configured, failed;
            GLenum geometryformat;
            struct TemporalView
            {
                matrix4 projection, unjittered, rotation, viewprojection, world;
                vec camera;
                vec2 jitter;
                vec4 ray;
            } currentview, previousview;

            bool samematrix(const matrix4 &a, const matrix4 &b)
            {
                return a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d;
            }
            GLuint changebuffer;
            size_t changecapacity;
            static_assert(sizeof(vec4) == 16, "Invalid physical history buffer layout");
            uint previousscenegeneration, previousstaticgeneration;
            std::vector<GPULight> previouslights, currentlights;
            std::vector<vec4> localchanges, sunchanges, changes;

            struct Caster
            {
                uint id, mask;
                uint64_t revision;
                vec lo, hi;
                float transform[12] = {};

                bool operator==(const Caster &other) const
                {
                    return mask == other.mask && revision == other.revision && lo == other.lo && hi == other.hi &&
                           !memcmp(transform, other.transform, sizeof(transform));
                }
            };
            std::vector<Caster> previouscasters, previousstaticcasters, currentcasters;

            template<class Record, class Key, class Changed>
            void eachchange(std::vector<Record> &previous, std::vector<Record> &current, Key key, Changed changed)
            {
                std::sort(current.begin(), current.end(), [&](const Record &a, const Record &b) { return key(a) < key(b); });
                size_t old = 0, next = 0;
                while(old < previous.size() || next < current.size())
                {
                    if(next == current.size() || (old < previous.size() && key(previous[old]) < key(current[next])))
                        changed(&previous[old++], static_cast<const Record *>(nullptr));
                    else if(old == previous.size() || key(current[next]) < key(previous[old]))
                        changed(static_cast<const Record *>(nullptr), &current[next++]);
                    else changed(&previous[old++], &current[next++]);
                }
                previous.swap(current);
                current.clear();
            }

            void addlightregion(const GPULight *light)
            {
                if(!light || (light->metadata[2] & (ENABLED | SECONDARY)) == 0) return;
                if(light->metadata[1] == SUN)
                {
                    sunchanges.emplace_back(vec(light->directionOuter), sinf(light->shapeInner[2]));
                    return;
                }
                const bool spot = (light->metadata[2] & SPOT_RT) != 0;
                vec center(light->positionRange);
                float radius = light->positionRange[3];
                if(spot && radius > 0) tightenspotbounds(*light, center, radius);
                if(radius > 0) localchanges.emplace_back(center, radius);
            }

            void collectcasterchanges(bool compare)
            {
                const auto add = [](const vec &lo, const vec &hi, uint mask)
                {
                    const vec center = vec(lo).add(hi).mul(0.5f);
                    const vec extent = vec(hi).sub(lo).mul(0.5f).add(0.001f);
                    changes.emplace_back(center, extent.magnitude());
                    changes.emplace_back(extent, float(mask));
                };
                const auto changed = [&](const Caster *old, const Caster *next)
                {
                    if(!compare || (old && next && *old == *next)) return;
                    if(old && next && old->mask == next->mask &&
                       old->lo.x <= next->hi.x && next->lo.x <= old->hi.x &&
                       old->lo.y <= next->hi.y && next->lo.y <= old->hi.y &&
                       old->lo.z <= next->hi.z && next->lo.z <= old->hi.z)
                    {
                        add(vec(old->lo).min(next->lo), vec(old->hi).max(next->hi), old->mask);
                        return;
                    }
                    if(old) add(old->lo, old->hi, old->mask);
                    if(next) add(next->lo, next->hi, next->mask);
                };
                const uint generation = raytracing::generation(), staticgeneration = raytracing::staticgeneration();
                if(!compare || generation != previousscenegeneration)
                {
                    raytracing::visitresidentinstances([](uint id, uint mask, unsigned long long signature, const float *bounds,
                                                           const float *transform, void *)
                    {
                        Caster caster = { id, mask, signature, vec(bounds), vec(bounds + 3) };
                        memcpy(caster.transform, transform, sizeof(caster.transform));
                        currentcasters.push_back(caster);
                    }, nullptr);
                    eachchange(previouscasters, currentcasters, [](const Caster &caster) { return caster.id; }, changed);
                    previousscenegeneration = generation;
                }
                if(!compare || staticgeneration != previousstaticgeneration)
                {
                    raytracing::visitstaticcasters([](uint id, uint mask, uint revision, const vec &lo, const vec &hi, void *)
                    {
                        currentcasters.push_back({ id, mask, revision, lo, hi });
                    }, nullptr);
                    eachchange(previousstaticcasters, currentcasters, [](const Caster &caster) { return caster.id; }, changed);
                    previousstaticgeneration = staticgeneration;
                }
            }

            struct ChangeBinding
            {
                GLint generic = 0, previous = 0;
                GLint64 offset = 0, size = 0;
                bool bound = false;

                bool bind()
                {
                    if(changes.empty()) return true;
                    GLint64 limit = 0;
                    glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
                    const size_t bytes = changes.size()*sizeof(vec4);
                    if(bytes > size_t(limit)) return false;
                    if(!changebuffer) glGenBuffers_(1, &changebuffer);
                    if(!changebuffer) return false;
                    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, CHANGE_BINDING, &previous);
                    if(previous)
                    {
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, CHANGE_BINDING, &offset);
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, CHANGE_BINDING, &size);
                    }
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, changebuffer);
                    if(bytes > changecapacity)
                    {
                        const size_t capacity = min(max(bytes, changecapacity*2), size_t(limit));
                        glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(capacity), nullptr, GL_STREAM_DRAW);
                        if(glGetError() == GL_NO_ERROR) changecapacity = capacity;
                    }
                    bool uploaded = bytes <= changecapacity;
                    if(uploaded)
                    {
                        glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(bytes), changes.data());
                        uploaded = glGetError() == GL_NO_ERROR;
                    }
                    if(uploaded)
                    {
                        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, CHANGE_BINDING, changebuffer);
                        bound = true;
                    }
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                    return uploaded;
                }

                ~ChangeBinding()
                {
                    if(!bound) return;
                    if(size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, CHANGE_BINDING, previous, GLintptr(offset), GLsizeiptr(size));
                    else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, CHANGE_BINDING, previous);
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                }
            };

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

            void releasehistorytextures(int index)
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
                    if(i != GEOMETRY_HISTORY && (signals & (1 << i)) == 0)
                    {
                        buffers[i] = GL_NONE;
                        continue;
                    }
                    buffers[i] = attachments[i];
                    if(!history[i][0])
                    {
                        if(i == GEOMETRY_HISTORY)
                        {
                            const GLenum channels = geometryformat == GL_RGBA32F ? GL_RGBA : geometryformat == GL_RG32F ? GL_RG : GL_RED;
                            allocatetextures(i, geometryformat, channels);
                        }
                        else allocatetextures(i, GL_RGBA32F, GL_RGBA);
                    }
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
                        const bool readable = i == GEOMETRY_HISTORY ? valid != 0 : (valid & (1 << i)) != 0;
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
            geometryformat = 0;
            if(changebuffer) glDeleteBuffers_(1, &changebuffer);
            changebuffer = 0;
            changecapacity = 0;
            previouslights.clear();
            previouscasters.clear();
            previousstaticcasters.clear();
        }

        VARFP(lightingtemporal, 0, 1, 1, {
            invalidatelightinghistory(TEMPORAL_DIRECT);
            if(!lightingtemporal && (history[DIRECT_HISTORY][0] || history[DIRECT_HISTORY][1])) releasehistorytextures(DIRECT_HISTORY);
            failed = 0;
        });
        VARFP(skylightingtemporal, 0, 1, 1, {
            invalidatelightinghistory(TEMPORAL_SKY);
            if(!skylightingtemporal && (history[SKY_HISTORY][0] || history[SKY_HISTORY][1])) releasehistorytextures(SKY_HISTORY);
            failed = 0;
        });
        VARFP(lightingtemporalframes, 1, 32, 255, invalidatelightinghistory(TEMPORAL_DIRECT));
        VARFP(skylightingtemporalframes, 1, 64, 255, invalidatelightinghistory(TEMPORAL_SKY));
        VARFP(lightingtemporalvalidation, 0, 1, 1, invalidatelightinghistory());
        VAR(lightingtemporaldebug, 0, 0, 9);
        VAR(lightingtemporalsignal, 0, 0, 1);
        VAR(lightingtemporalreason, 0, 0, 15);
        extern int lightingsky;

        void invalidatelegacyhistory(int signals)
        {
            if(!lightingtemporalvalidation) invalidatelightinghistory(signals);
        }

        void collecttemporallights(const GPULight *statics, int staticcount, const GPULight *dynamics, int dynamiccount)
        {
            localchanges.clear();
            sunchanges.clear();
            const auto collect = [](const GPULight *lights, int count)
            {
                loopi(count)
                {
                    const GPULight &light = lights[i];
                    if(light.metadata[1] != SKY && (light.metadata[2] & DELTA) == 0) currentlights.push_back(light);
                }
            };
            collect(statics, staticcount);
            collect(dynamics, dynamiccount);
            eachchange(previouslights, currentlights, [](const GPULight &light) { return light.metadata[0]; },
                       [](const GPULight *old, const GPULight *next)
            {
                if(!(valid & TEMPORAL_DIRECT) || (old && next && !memcmp(old, next, sizeof(*old)))) return;
                auto &regions = (old ? old->metadata[1] : next->metadata[1]) == SUN ? sunchanges : localchanges;
                const size_t first = regions.size();
                addlightregion(old);
                addlightregion(next);
                if(regions.size() == first + 2 && regions[first] == regions.back()) regions.pop_back();
            });
        }

        int temporalrequests()
        {
            if((width && (width != vieww || height != viewh)) || (!lightingtemporal && !skylightingtemporal))
                cleanuptemporal();
            if(editmode && fullbright) return 0;
            return (lightingtemporal ? TEMPORAL_DIRECT : 0) | (skylightingtemporal && lightingsky && skyactive() ? TEMPORAL_SKY : 0);
        }

        Shader *loadtemporalshader(const DirectLayout &layout, bool debug)
        {
            const int mode = layout.mode == SINGLE ? 0 : layout.mode == RESOLVE ? 1 : 2;
            defformatstring(name, "physicallighting_temporal_%d_%d_%d_%d", mode, layout.depthformat, lightingtemporalvalidation, int(debug));
            const char *command = "exec sauerract/config/glsl/lighting/temporal.cfg; physicallighttemporalshader %s %d %d %d";
            Shader *shader = generateshader(name, command, name, mode, lightingtemporalvalidation, int(debug));
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadtemporaldebugshader()
        {
            Shader *shader = generateshader("physicallighting_temporal_debug",
                                           "exec sauerract/config/glsl/lighting/temporaldebug.cfg; physicallighttemporaldebugshader");
            return shader != nullshader ? shader : nullptr;
        }

        void capturetemporalview()
        {
            currentview.projection = projmatrix;
            currentview.unjittered = nojittermatrix;
            currentview.rotation = cammatrix;
            currentview.rotation.d = vec4(0, 0, 0, 1);
            currentview.viewprojection = camprojmatrix;
            currentview.world = linearworldmatrix;
            currentview.camera = camera1->o;
            currentview.jitter = vec2(0.5f*(nojittermatrix.c.x - projmatrix.c.x), 0.5f*(nojittermatrix.c.y - projmatrix.c.y));
            // Cube's perspective projection has clip.w = -eye.z.
            currentview.ray = vec4(2.0f/(vieww*projmatrix.a.x), 2.0f/(viewh*projmatrix.b.y),
                                   (projmatrix.c.x - 1.0f)/projmatrix.a.x, (projmatrix.c.y - 1.0f)/projmatrix.b.y);
        }

        TemporalOutput reconstructlighting(Shader &program, int samples, int signals, const Shader *visibility, bool offsetreceiver)
        {
            if(width != vieww || height != viewh)
            {
                cleanuptemporal();
                width = vieww;
                height = viewh;
            }
            const GLenum format = lightingtemporaldebug ? GL_RGBA32F : lightingtemporalvalidation ? GL_RG32F : GL_R32F;
            if(geometryformat != format)
            {
                if(history[GEOMETRY_HISTORY][0]) releasehistorytextures(GEOMETRY_HISTORY);
                geometryformat = format;
                failed = 0;
                invalidatelightinghistory();
            }
            if(failed == signals || width <= 0 || height <= 0)
            {
                invalidatelightinghistory();
                return {};
            }
            const HistoryLayout current = { samples, gdepthformat, tqaa, visibility, offsetreceiver,
                                            nearplane, float(farplane), pbrroughnessscale, pbrspecularscale };
            if(!(current == previouslayout) || (valid && currentview.camera.dist(previousview.camera) > 64.0f)) invalidatelightinghistory();
            valid &= signals;

            GLint previousfbo;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
            if(!setuphistory(signals, previousfbo))
            {
                cleanuptemporal();
                width = vieww;
                height = viewh;
                geometryformat = format;
                failed = signals;
                conoutf(CON_WARN, "Physical lighting could not allocate temporal history. Using raw signals.");
                return {};
            }

            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, historyfbos[side]);
            const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
            {
                profiling::Scope timer(profiling::PHYSICAL_TEMPORAL);
                ChangeBinding changed;
                int localend = 0, sunend = 0;
                if(lightingtemporalvalidation)
                {
                    changes.clear();
                    if(signals & TEMPORAL_DIRECT)
                    {
                        snapshottemporallights();
                        changes.insert(changes.end(), localchanges.begin(), localchanges.end());
                        localend = int(changes.size());
                        if(visibility) changes.insert(changes.end(), sunchanges.begin(), sunchanges.end());
                        sunend = int(changes.size());
                    }
                    collectcasterchanges(valid != 0);
                    if(!changed.bind())
                    {
                        invalidatelightinghistory();
                        changes.clear();
                        localend = sunend = 0;
                    }
                }
                const PreviousTextures textures;
                program.set();
                LOCALPARAMI(physicalTemporalSettings, signals, valid, lightingtemporalframes, skylightingtemporalframes);
                LOCALPARAMI(physicalTemporalSamples, samples);
                LOCALPARAM(physicalCurrentWorld, currentview.world);
                if(lightingtemporalvalidation)
                {
                    const LightStorage storage = lightstorage();
                    LOCALPARAMI(physicalLightCounts, storage.staticcount, storage.dynamiccount);
                    LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE);
                    LOCALPARAMI(physicalTemporalChanges, localend, sunend, int(changes.size()), visibility ? temporalskyoccluders() : 0);
                    LOCALPARAMI(physicalTemporalSun, visibility && storage.sunactive ? storage.sunslot : -1);
                    LOCALPARAMI(physicalTemporalTrace, visibility != nullptr);
                    LOCALPARAMF(physicalTemporalSkyFrames, temporalskyframes());
                    LOCALPARAM(physicalCurrentRay, currentview.ray);
                }
                if(valid)
                {
                    LOCALPARAM(physicalTemporalJitterDelta, vec2(previousview.jitter).sub(currentview.jitter));
                    if(lightingtemporalvalidation)
                    {
                        const bool samerotation = samematrix(currentview.rotation, previousview.rotation);
                        // Relative translation avoids projecting a large world origin back out of a nearby receiver.
                        const vec offset = vec(currentview.camera).sub(previousview.camera);
                        matrix4 topreviouseye;
                        if(samerotation) topreviouseye.identity();
                        else
                        {
                            matrix4 fromcurrenteye;
                            fromcurrenteye.transpose(currentview.rotation);
                            topreviouseye.muld(previousview.rotation, fromcurrenteye);
                        }
                        topreviouseye.d = vec4(previousview.rotation.transform<vec>(offset), 1.0f);
                        LOCALPARAM(physicalToPreviousEye, topreviouseye);
                        LOCALPARAM(physicalPreviousRotation, previousview.rotation);
                        LOCALPARAM(physicalPreviousRay, previousview.ray);
                        LOCALPARAM(physicalPreviousProjection, previousview.projection);
                        LOCALPARAMI(physicalStationaryView, samerotation && offset.iszero() &&
                                                           samematrix(currentview.unjittered, previousview.unjittered));
                    }
                    else
                    {
                        LOCALPARAM(physicalPreviousProjection, previousview.viewprojection);
                        LOCALPARAM(physicalPreviousWorld, previousview.world);
                    }
                }
                screenquad();
            }
            if(firstdraw) endshaderfirstdraw(program, firstdraw);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
            const TemporalOutput output = { signals & TEMPORAL_DIRECT ? history[DIRECT_HISTORY][side] : 0,
                                            signals & TEMPORAL_SKY ? history[SKY_HISTORY][side] : 0, history[GEOMETRY_HISTORY][side] };
            previousview = currentview;
            previouslayout = current;
            valid = signals;
            side ^= 1;
            return output;
        }
    }
}
