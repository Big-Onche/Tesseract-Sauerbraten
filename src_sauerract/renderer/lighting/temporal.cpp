#include "../../engine/engine.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "../renderer.h"
#include "lighting.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <vector>

extern int tqaa;

namespace renderer
{
    namespace lighting
    {
        VAR(lightinghistorytiles, 0, 1, 1);
        VAR(lightinghistoryprofile, 0, 0, 1);
        VAR(lightingfiltertraffic, 0, 1, 2);

        namespace
        {
            enum { DIRECT_HISTORY, SKY_HISTORY, GEOMETRY_HISTORY, DIRECT_MOMENTS, SKY_MOMENTS, HISTORY_COUNT, CHANGE_BINDING = 6 };
            const GLenum attachments[HISTORY_COUNT] =
            {
                GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3, GL_COLOR_ATTACHMENT4
            };

            void allocaterectangle(GLuint texture, GLenum format, GLenum channels, int width, int height)
            {
                if(!texture) return;
                glBindTexture(GL_TEXTURE_RECTANGLE, texture);
                glTexImage2D(GL_TEXTURE_RECTANGLE, 0, format, width, height, 0, channels, GL_FLOAT, nullptr);
                glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }

            struct ScopedFilterTexture
            {
                int unit;
                GLint texture = 0, sampler = 0;

                ScopedFilterTexture(int unit, GLuint name) : unit(name ? unit : -1)
                {
                    if(!name) return;
                    glActiveTexture_(GL_TEXTURE0 + unit);
                    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &texture);
                    glGetIntegeri_v_(GL_SAMPLER_BINDING, unit, &sampler);
                    glBindSampler_(unit, 0);
                    glBindTexture(GL_TEXTURE_RECTANGLE, name);
                    glActiveTexture_(GL_TEXTURE0);
                }

                ~ScopedFilterTexture()
                {
                    if(unit < 0) return;
                    glActiveTexture_(GL_TEXTURE0 + unit);
                    glBindTexture(GL_TEXTURE_RECTANGLE, texture);
                    glBindSampler_(unit, sampler);
                    glActiveTexture_(GL_TEXTURE0);
                }
            };

            struct FilterGuide
            {
                GLuint texture = 0, fbo = 0, threshold = 0;
                bool failed = false, thresholdfailed = false;

                void cleanup()
                {
                    if(fbo) glDeleteFramebuffers_(1, &fbo);
                    if(texture) glDeleteTextures(1, &texture);
                    if(threshold) glDeleteTextures(1, &threshold);
                    *this = {};
                }

                bool setup(int width, int height, GLint previousfbo)
                {
                    if(texture) return true;
                    if(failed) return false;
                    GLint previous = 0;
                    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous);
                    glGenTextures(1, &texture);
                    glGenFramebuffers_(1, &fbo);
                    allocaterectangle(texture, GL_RGBA32F, GL_RGBA, width, height);
                    glBindTexture(GL_TEXTURE_RECTANGLE, GLuint(previous));
                    if(fbo)
                    {
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo);
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, texture, 0);
                        glDrawBuffers_(1, attachments);
                    }
                    const bool ready = texture && fbo && glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, GLuint(previousfbo));
                    if(!ready)
                    {
                        cleanup();
                        failed = true;
                    }
                    return ready;
                }

                bool attachthreshold(int width, int height)
                {
                    if(thresholdfailed) return false;
                    if(!threshold)
                    {
                        GLint previous = 0;
                        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previous);
                        glGenTextures(1, &threshold);
                        allocaterectangle(threshold, GL_R32F, GL_RED, width, height);
                        glBindTexture(GL_TEXTURE_RECTANGLE, GLuint(previous));
                    }
                    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_RECTANGLE, threshold, 0);
                    glDrawBuffers_(3, attachments);
                    if(threshold && glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
                    detachthreshold();
                    thresholdfailed = true;
                    return false;
                }

                void detachthreshold()
                {
                    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_RECTANGLE, 0, 0);
                    glDrawBuffers_(2, attachments);
                }

                void releasethreshold()
                {
                    if(threshold) glDeleteTextures(1, &threshold);
                    threshold = 0;
                    thresholdfailed = false;
                }
            };

            GLuint spatialtileprogram;
            bool spatialtileattempted;

            bool fullfilterviewport(int width, int height)
            {
                if(glIsEnabled(GL_SCISSOR_TEST)) return false;
                GLint viewport[4];
                glGetIntegerv(GL_VIEWPORT, viewport);
                if(viewport[0] || viewport[1] || viewport[2] != width || viewport[3] != height) return false;
                GLboolean channels[4];
                glGetBooleanv(GL_COLOR_WRITEMASK, channels);
                return channels[0] && channels[1] && channels[2] && channels[3];
            }

            Shader *loadfilterguideshader(bool multisample)
            {
                defformatstring(name, "physicallighting_filterguide_%d", int(multisample));
                Shader *shader = generateshader(name, "physicallightfilterguideshader %s %d", name, int(multisample));
                return shader != nullshader ? shader : nullptr;
            }

            GLuint loadspatialtileprogram()
            {
                if(spatialtileattempted) return spatialtileprogram;
                spatialtileattempted = true;
                char *source = executestr("physicallightspatialtilesource");
                if(source && *source)
                {
                    const char *sources[] = { "#version 430\n", source };
                    spatialtileprogram = compilecomputeprogram("Physical spatial stride 2", sources, 2);
                }
                delete[] source;
                return spatialtileprogram;
            }

            bool filterspatialtile(GLuint program, GLuint threshold, GLuint radiance, GLuint variance, int width, int height,
                                   const matrix4 &projection, float time)
            {
                const ScopedFilterTexture thresholdbinding(14, threshold);
                constexpr GLenum imageparams[] = { GL_IMAGE_BINDING_NAME, GL_IMAGE_BINDING_LEVEL, GL_IMAGE_BINDING_LAYERED,
                                                   GL_IMAGE_BINDING_LAYER, GL_IMAGE_BINDING_ACCESS, GL_IMAGE_BINDING_FORMAT };
                GLint previous = 0, images[2][6];
                glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
                loopi(2) loopj(6) glGetIntegeri_v_(imageparams[j], i, &images[i][j]);
                glBindImageTexture_(0, radiance, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
                glBindImageTexture_(1, variance, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
                glUseProgram_(program);
                glUniform1f_(glGetUniformLocation_(program, "physicalSpatialTime"), time);
                glUniform2f_(glGetUniformLocation_(program, "physicalVarianceClip"), nearplane, float(farplane));
                glUniform4f_(glGetUniformLocation_(program, "physicalVarianceProjection"), projection.c.z, projection.d.z,
                             projection.c.w, projection.d.w);
                const bool ready = glGetError() == GL_NO_ERROR;
                if(ready) glDispatchCompute_((width + 7)/8, (height + 7)/8, 1);
                const bool dispatched = ready && glGetError() == GL_NO_ERROR;
                if(dispatched) glMemoryBarrier_(GL_TEXTURE_FETCH_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                loopi(2)
                {
                    const GLint *image = images[i];
                    if(image[0]) glBindImageTexture_(i, image[0], image[1], image[2], image[3], image[4], image[5]);
                    else glBindImageTexture_(i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32F);
                }
                glUseProgram_(GLuint(previous));
                return dispatched;
            }
            struct TemporalView
            {
                matrix4 projection, unjittered, rotation, viewprojection, world;
                vec camera;
                vec2 jitter;
                vec4 ray;
            } currentview;

            bool samematrix(const matrix4 &a, const matrix4 &b)
            {
                return a.a == b.a && a.b == b.b && a.c == b.c && a.d == b.d;
            }
            static_assert(sizeof(vec4) == 16, "Invalid physical history buffer layout");
            std::vector<GPULight> previouslights, currentlights;
            std::vector<vec4> localchanges, sunchanges;
            bool lightchangescollected;
            int checkerboardstreams;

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

            struct PublishedCasters
            {
                uint dynamicgeneration = 0, staticgeneration = 0;
                bool dynamicvalid = false, staticvalid = false;
                std::vector<Caster> dynamic, statics;
            } published;

            template<class Record, class Key, class Changed>
            void sortedchanges(const std::vector<Record> &previous, const std::vector<Record> &current, Key key, Changed changed)
            {
                size_t old = 0, next = 0;
                while(old < previous.size() || next < current.size())
                {
                    if(next == current.size() || (old < previous.size() && key(previous[old]) < key(current[next])))
                        changed(&previous[old++], static_cast<const Record *>(nullptr));
                    else if(old == previous.size() || key(current[next]) < key(previous[old]))
                        changed(static_cast<const Record *>(nullptr), &current[next++]);
                    else changed(&previous[old++], &current[next++]);
                }
            }

            template<class Record, class Key, class Changed>
            void eachchange(std::vector<Record> &previous, std::vector<Record> &current, Key key, Changed changed)
            {
                std::sort(current.begin(), current.end(), [&](const Record &a, const Record &b) { return key(a) < key(b); });
                sortedchanges(previous, current, key, changed);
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

            struct ChangeWord
            {
                uint data[4];
            };
            static_assert(sizeof(ChangeWord) == sizeof(vec4), "Invalid physical history word layout");

            struct ChangePacket
            {
                GLuint buffer = 0;
                size_t capacity = 0;
                std::vector<vec4> regions;
                int sunend = 0, tiles = -1, pairs = 0, counter = -1;
                bool direct = false, delta = false;
            };
            std::vector<ChangePacket> changepackets;
            std::vector<ChangeWord> changewords;
            size_t activepackets, changeuploadbytes;

            bool localcasteroverlap(const GPULight &light, const vec4 &caster, const vec4 &attributes)
            {
                const float inverseRange2 = light.shapeInner[2];
                if(!(inverseRange2 > 0) || !std::isfinite(inverseRange2)) return true;
                const uint32_t type = light.metadata[1];
                const float source = type == DISK || type == RECTANGLE ? light.directionOuter[3] :
                                     light.shapeInner[0] + (type == CAPSULE ? 0.5f*light.shapeInner[1] : 0.0f);
                const float reach = max(0.0f, source) + max(light.positionRange[3], 1.0f/sqrtf(inverseRange2));
                // Every receiver-to-source segment lies inside the influence sphere. The shader expands the
                // caster by at most the emitter radius. Pad the component bounds for the shader's float math.
                const vec center(light.positionRange), changed(caster), extent(attributes);
                loopi(3)
                {
                    const float pad = 32.0f*FLT_EPSILON*(1.0f + fabsf(center[i]) + fabsf(changed[i]) + extent[i] + reach);
                    if(fabsf(center[i] - changed[i]) > extent[i] + reach + pad) return false;
                }
                return true;
            }

            void appendshadowtiles(ChangePacket &packet)
            {
                if(!lightinghistorytiles || !packet.direct || packet.sunend == int(packet.regions.size())) return;
                const LightStorage storage = lightstorage();
                const int columns = storage.gridwidth, rows = (viewh + LOCAL_LIGHT_TILE_SIZE - 1)/LOCAL_LIGHT_TILE_SIZE;
                if(columns <= 0 || rows <= 0) return;
                int lights = 0;
                const LocalLightBounds *bounds = localreceiverbounds(lights);
                const int casters = (int(packet.regions.size()) - packet.sunend)/2;
                constexpr size_t maxpairs = 1 << 18;
                if(size_t(lights)*casters > 4*maxpairs || size_t(columns)*rows > maxpairs) return;

                struct ShadowPair
                {
                    int light, caster;
                };
                const auto foreachTile = [columns](const LocalLightBounds &rect, const auto &visit)
                {
                    for(int y = rect.y1; y <= rect.y2; ++y)
                        for(int x = rect.x1; x <= rect.x2; ++x) visit(y*columns + x);
                };
                std::vector<ShadowPair> matches;
                std::vector<uint> counts(columns*rows, 0);
                size_t entries = 0;
                const uint staticcasters = raytracing::WORLD | raytracing::STATIC_MODEL;
                loopi(lights)
                {
                    const LocalLightBounds &rect = bounds[i];
                    const uint32_t flags = rect.flags;
                    if(!(flags & SHADOW) || (!packet.delta && (flags & DELTA)) || !(flags & (POINT_RT | SPOT_RT | AREA_RT))) continue;
                    const GPULight &light = storedlight(rect.slot);
                    const size_t tiles = size_t(rect.x2 - rect.x1 + 1)*(rect.y2 - rect.y1 + 1);
                    for(int caster = packet.sunend; caster < int(packet.regions.size()); caster += 2)
                    {
                        const vec4 &attributes = packet.regions[caster + 1];
                        if(!(uint(attributes.w) & staticcasters) && !(flags & DYNAMIC_SHADOW)) continue;
                        if(!localcasteroverlap(light, packet.regions[caster], attributes)) continue;
                        if(tiles > maxpairs - entries) return;
                        entries += tiles;
                        matches.push_back({ i, caster });
                        foreachTile(rect, [&](int tile) { ++counts[tile]; });
                    }
                }
                if(!entries)
                {
                    packet.tiles = -2; // The coarse lists contain no candidate local shadow pairs.
                    return;
                }

                packet.tiles = int(changewords.size());
                packet.pairs = packet.tiles + int((counts.size() + 1)/2);
                changewords.resize(packet.pairs + (entries + 1)/2);
                uint next = 0;
                loopi(counts.size())
                {
                    uint *header = changewords[packet.tiles + i/2].data + 2*(i & 1);
                    header[0] = next;
                    next += counts[i];
                    header[1] = next;
                    counts[i] = header[0];
                }
                for(const ShadowPair &pair : matches)
                {
                    const LocalLightBounds &rect = bounds[pair.light];
                    foreachTile(rect, [&](int tile)
                    {
                        const uint index = counts[tile]++;
                        uint *entry = changewords[packet.pairs + index/2].data + 2*(index & 1);
                        entry[0] = uint(pair.caster);
                        entry[1] = uint(rect.slot);
                    });
                }
            }

            bool uploadchanges(ChangePacket &packet, GLint64 limit)
            {
                const size_t bytes = changewords.size()*sizeof(ChangeWord);
                if(bytes > size_t(limit)) return false;
                if(!packet.buffer) glGenBuffers_(1, &packet.buffer);
                if(!packet.buffer) return false;
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, packet.buffer);
                if(bytes > packet.capacity)
                {
                    const size_t capacity = min(max(bytes, packet.capacity*2), size_t(limit));
                    glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(capacity), nullptr, GL_STREAM_DRAW);
                    if(glGetError() != GL_NO_ERROR) return false;
                    packet.capacity = capacity;
                }
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(bytes), changewords.data());
                if(glGetError() != GL_NO_ERROR) return false;
                changeuploadbytes += bytes;
                return true;
            }

            struct ChangeBinding
            {
                GLint generic = 0, previous = 0;
                GLint64 offset = 0, size = 0;
                bool bound = false;
                int tiles = -1, pairs = 0, counter = -1;

                bool bind(const std::vector<vec4> &changes, int sunend, bool direct, bool delta)
                {
                    if(changes.empty()) return true;
                    direct = direct && lightinghistorytiles && sunend < int(changes.size());
                    delta = direct && delta;
                    const size_t bytes = changes.size()*sizeof(vec4);
                    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, CHANGE_BINDING, &previous);
                    if(previous)
                    {
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, CHANGE_BINDING, &offset);
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, CHANGE_BINDING, &size);
                    }
                    size_t index = 0;
                    for(; index < activepackets; ++index)
                    {
                        const ChangePacket &packet = changepackets[index];
                        if(packet.sunend == sunend && packet.direct == direct && packet.delta == delta &&
                           packet.regions.size() == changes.size() && !memcmp(packet.regions.data(), changes.data(), bytes)) break;
                    }
                    if(index == changepackets.size()) changepackets.emplace_back();
                    ChangePacket &packet = changepackets[index];
                    if(index == activepackets)
                    {
                        GLint64 limit = 0;
                        glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
                        packet.regions = changes;
                        packet.sunend = sunend;
                        packet.direct = direct;
                        packet.delta = delta;
                        packet.tiles = -1;
                        packet.pairs = 0;
                        packet.counter = lightinghistoryprofile && glMemoryBarrier_ && glGetBufferSubData_ ? int(changes.size()) : -1;
                        const size_t prefix = changes.size() + int(packet.counter >= 0);
                        changewords.resize(prefix);
                        memcpy(changewords.data(), changes.data(), bytes);
                        if(packet.counter >= 0) changewords[packet.counter] = {};
                        appendshadowtiles(packet);
                        if(!uploadchanges(packet, limit))
                        {
                            packet.tiles = packet.counter = -1;
                            changewords.resize(changes.size());
                            if(!uploadchanges(packet, limit))
                            {
                                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                                return false;
                            }
                        }
                        ++activepackets;
                    }
                    tiles = packet.tiles;
                    pairs = packet.pairs;
                    counter = packet.counter;
                    glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, CHANGE_BINDING, packet.buffer);
                    bound = true;
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                    return true;
                }

                ~ChangeBinding()
                {
                    if(!bound) return;
                    if(counter >= 0) glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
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
            };

            int historysize(int mask)
            {
                return mask & (1 << SKY_MOMENTS) ? HISTORY_COUNT : mask & (1 << DIRECT_MOMENTS) ? SKY_MOMENTS : DIRECT_MOMENTS;
            }

            struct CasterChanges
            {
                uint previousscenegeneration, previousstaticgeneration;
                std::vector<Caster> previouscasters, previousstaticcasters;
                std::vector<vec4> changes;

                void collectcasterchanges(bool compare)
                {
                    const auto add = [&](const vec &lo, const vec &hi, uint mask)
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
                    const auto id = [](const Caster &caster) { return caster.id; };
                    if(!compare || generation != previousscenegeneration)
                    {
                        if(!published.dynamicvalid || published.dynamicgeneration != generation)
                        {
                            published.dynamic.clear();
                            raytracing::visitresidentinstances([](uint id, uint mask, unsigned long long signature, const float *bounds,
                                                                   const float *transform, void *data)
                            {
                                Caster caster = { id, mask, signature, vec(bounds), vec(bounds + 3) };
                                memcpy(caster.transform, transform, sizeof(caster.transform));
                                static_cast<std::vector<Caster> *>(data)->push_back(caster);
                            }, &published.dynamic);
                            std::sort(published.dynamic.begin(), published.dynamic.end(),
                                      [](const Caster &a, const Caster &b) { return a.id < b.id; });
                            published.dynamicgeneration = generation;
                            published.dynamicvalid = true;
                        }
                        if(compare) sortedchanges(previouscasters, published.dynamic, id, changed);
                        previouscasters = published.dynamic;
                        previousscenegeneration = generation;
                    }
                    if(!compare || staticgeneration != previousstaticgeneration)
                    {
                        if(!published.staticvalid || published.staticgeneration != staticgeneration)
                        {
                            published.statics.clear();
                            raytracing::visitstaticcasters([](uint id, uint mask, uint revision, const vec &lo, const vec &hi, void *data)
                            {
                                static_cast<std::vector<Caster> *>(data)->push_back({ id, mask, revision, lo, hi });
                            }, &published.statics);
                            std::sort(published.statics.begin(), published.statics.end(),
                                      [](const Caster &a, const Caster &b) { return a.id < b.id; });
                            published.staticgeneration = staticgeneration;
                            published.staticvalid = true;
                        }
                        if(compare) sortedchanges(previousstaticcasters, published.statics, id, changed);
                        previousstaticcasters = published.statics;
                        previousstaticgeneration = staticgeneration;
                    }
                }
            };

            struct TemporalBuffers : CasterChanges
            {
                GLuint history[HISTORY_COUNT][2], historyfbos[2];
                int width, height, side, valid, configured, failed;
                GLenum geometryformat;
                GLuint variancefbo, variancetexture;
                int varianceconfigured, variancefailed, previousvariance, varianceseeds;
                int nativewidth, nativeheight;
                SpatialBuffers spatialbuffers[2];
                FilterGuide filterguide;
                TemporalView previousview;
                HistoryLayout previouslayout;

                void cleanup();
                TemporalOutput reconstruct(Shader &program, Shader *variance, Shader *spatial, int samples, int signals,
                                           const Shader *visibility, bool offsetreceiver, LightingStatistics demand, SpatialOutput &filtered,
                                           int w, int h, int stream);

                void retainsignals(int signals)
                {
                    valid &= signals;
                    retainmoments(signals);
                    loopi(2) if(!(signals & (1 << i)))
                    {
                        if(history[i][0] || history[i][1]) releasehistorytextures(i);
                        if(spatialbuffers[i].fbo[0] || spatialbuffers[i].failed) spatialbuffers[i].cleanup();
                    }
                    if(!signals) cleanup();
                }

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
                    for(GLuint texture : history[index]) allocaterectangle(texture, format, channels, width, height);
                }

                bool setuphistory(int mask, GLint previousfbo)
                {
                    if(configured == mask) return true;
                    releasehistoryfbos();
                    GLint previoustexture;
                    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
                    GLenum buffers[HISTORY_COUNT];
                    bool complete = true;
                    const int count = historysize(mask);
                    loopi(count)
                    {
                        if(i != GEOMETRY_HISTORY && (mask & (1 << i)) == 0)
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
                            else if(i >= DIRECT_MOMENTS) allocatetextures(i, GL_RG32F, GL_RG);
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
                        loopi(count)
                        {
                            if(buffers[i] != GL_NONE)
                                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachments[i], GL_TEXTURE_RECTANGLE, history[i][target], 0);
                        }
                        glDrawBuffers_(count, buffers);
                        complete &= glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                    }
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
                    if(complete) configured = mask;
                    return complete;
                }

                void releasevariance()
                {
                    if(variancefbo) glDeleteFramebuffers_(1, &variancefbo);
                    if(variancetexture) glDeleteTextures(1, &variancetexture);
                    variancefbo = variancetexture = 0;
                    varianceconfigured = varianceseeds = 0;
                }

                void setvarianceseeds(int signals)
                {
                    if(varianceseeds == signals) return;
                    GLenum buffers[] = { attachments[0], GL_NONE, GL_NONE };
                    loopi(2)
                    {
                        const GLuint texture = signals & (1 << i) ? spatialbuffers[i].radiance[0] : 0;
                        glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachments[i + 1], GL_TEXTURE_RECTANGLE, texture, 0);
                        if(texture) buffers[i + 1] = attachments[i + 1];
                    }
                    glDrawBuffers_(3, buffers);
                    varianceseeds = signals;
                }

                void retainmoments(int signals)
                {
                    loopi(2) if(!(signals & (1 << i)) && (history[DIRECT_MOMENTS + i][0] || history[DIRECT_MOMENTS + i][1]))
                        releasehistorytextures(DIRECT_MOMENTS + i);
                    previousvariance &= signals;
                }

                bool setupvariance(int signals, GLint previousfbo)
                {
                    if(varianceconfigured == signals) return true;
                    releasevariance();
                    GLint previoustexture;
                    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
                    glGenTextures(1, &variancetexture);
                    glGenFramebuffers_(1, &variancefbo);
                    if(!variancetexture || !variancefbo)
                    {
                        releasevariance();
                        return false;
                    }
                    const bool both = signals == TEMPORAL_ALL;
                    allocaterectangle(variancetexture, both ? GL_RG32F : GL_R32F, both ? GL_RG : GL_RED, width, height);
                    glBindTexture(GL_TEXTURE_RECTANGLE, previoustexture);
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, variancefbo);
                    glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, variancetexture, 0);
                    glDrawBuffers_(1, attachments);
                    const bool complete = glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
                    if(!complete) releasevariance();
                    else varianceconfigured = signals;
                    return complete;
                }

                struct HistoryTextures
                {
                    const int count;
                    GLint textures[HISTORY_COUNT], samplers[HISTORY_COUNT];

                    HistoryTextures(const GLuint (&history)[HISTORY_COUNT][2], int index, int signals, int statistics)
                        : count(historysize(signals | (statistics << DIRECT_MOMENTS)))
                    {
                        const int mask = signals | (signals ? 1 << GEOMETRY_HISTORY : 0) | (statistics << DIRECT_MOMENTS);
                        loopi(count)
                        {
                            glActiveTexture_(GL_TEXTURE8 + i);
                            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &textures[i]);
                            glGetIntegeri_v_(GL_SAMPLER_BINDING, 8 + i, &samplers[i]);
                            glBindSampler_(8 + i, 0);
                            glBindTexture(GL_TEXTURE_RECTANGLE, (mask & (1 << i)) != 0 ? history[i][index] : 0);
                        }
                        glActiveTexture_(GL_TEXTURE0);
                    }

                    ~HistoryTextures()
                    {
                        loopi(count)
                        {
                            glActiveTexture_(GL_TEXTURE8 + i);
                            glBindTexture(GL_TEXTURE_RECTANGLE, textures[i]);
                            glBindSampler_(8 + i, samplers[i]);
                        }
                        glActiveTexture_(GL_TEXTURE0);
                    }
                };

                void filterspatial(Shader &program, Shader *prepared, Shader *threshold, GLuint tile, GLuint geometry, int statistics,
                                   int signal, int iterations, SpatialOutput &output)
                {
                    const SpatialBuffers &buffers = spatialbuffers[signal];
                    GLint oldtexture[3], oldsampler[3];
                    loopi(3)
                    {
                        glActiveTexture_(GL_TEXTURE8 + i);
                        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &oldtexture[i]);
                        glGetIntegeri_v_(GL_SAMPLER_BINDING, 8 + i, &oldsampler[i]);
                        glBindSampler_(8 + i, 0);
                    }
                    glBindTexture(GL_TEXTURE_RECTANGLE, geometry);
                    const float time = totalmillis*0.001f;
                    const Shader *bound = nullptr;
                    int source = 0;
                    bool thresholdready = false;
                    loopi(iterations)
                    {
                        const int target = source ^ 1;
                        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, buffers.fbo[target]);
                        glActiveTexture_(GL_TEXTURE8);
                        glBindTexture(GL_TEXTURE_RECTANGLE, buffers.radiance[source]);
                        glActiveTexture_(GL_TEXTURE9);
                        glBindTexture(GL_TEXTURE_RECTANGLE, i ? buffers.variance[source] : variancetexture);
                        glActiveTexture_(GL_TEXTURE0);
                        const auto pass = signal == 0 ? profiling::PHYSICAL_DIRECT_SPATIAL_1 : profiling::PHYSICAL_SKY_SPATIAL_1;
                        profiling::Scope timer(profiling::Pass(pass + i));
                        if(i == 1 && thresholdready &&
                           filterspatialtile(tile, filterguide.threshold, buffers.radiance[target], buffers.variance[target],
                                             width, height, currentview.projection, time))
                        {
                            source = target;
                            continue;
                        }
                        if(!i && iterations > 1 && threshold && tile) thresholdready = filterguide.attachthreshold(width, height);
                        Shader &active = !i && thresholdready ? *threshold : i < 2 && prepared ? *prepared : program;
                        if(bound != &active)
                        {
                            active.set();
                            setdenoisegeometry(width, height, currentview.projection);
                            LOCALPARAMI(physicalSpatialGeometryOnly, 0);
                            LOCALPARAMF(physicalSpatialTime, time);
                            bound = &active;
                        }
                        LOCALPARAMI(physicalSpatialStep, 1 << i, !i && signal == 1 && statistics == TEMPORAL_ALL ? 1 : 0);
                        screenquad();
                        if(!i && thresholdready) filterguide.detachthreshold();
                        source = target;
                    }
                    loopi(3)
                    {
                        glActiveTexture_(GL_TEXTURE8 + i);
                        glBindTexture(GL_TEXTURE_RECTANGLE, oldtexture[i]);
                        glBindSampler_(8 + i, oldsampler[i]);
                    }
                    glActiveTexture_(GL_TEXTURE0);
                    output.radiance[signal] = buffers.radiance[source];
                    output.variance[signal] = buffers.variance[source];
                    output.signals |= 1 << signal;
                }
            };

            // Native direct and sky share geometry and draw together. Each reduced stream owns its own ping-pong state.
            TemporalBuffers histories[3];

            struct CheckerboardHistory : CasterChanges
            {
                TemporalView view;
                HistoryLayout layout;
                uint frame;
                int localend, sunend, nativewidth, nativeheight;
                bool packednormal, valid, reuse;
            };
            CheckerboardHistory checkerboardhistory[2];

            void preparelightchanges()
            {
                if(lightchangescollected) return;
                snapshottemporallights();
                lightchangescollected = true;
            }

            void appendlightchanges(std::vector<vec4> &changes, bool visibility, int &localend, int &sunend)
            {
                preparelightchanges();
                changes.insert(changes.end(), localchanges.begin(), localchanges.end());
                localend = int(changes.size());
                if(visibility) changes.insert(changes.end(), sunchanges.begin(), sunchanges.end());
                sunend = int(changes.size());
            }

            void bindhistorychanges(int localend, int sunend, int casterend, bool visibility, bool includeDelta, const ChangeBinding &binding)
            {
                const LightStorage storage = lightstorage();
                LOCALPARAMI(physicalLightCounts, storage.staticcount, storage.dynamiccount);
                LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE, storage.localgridbase);
                LOCALPARAMI(physicalTemporalChanges, localend, sunend, casterend, visibility ? temporalskyoccluders() : 0);
                LOCALPARAMI(physicalTemporalSun, visibility && storage.sunactive ? storage.sunslot : -1);
                LOCALPARAMI(physicalTemporalTrace, visibility);
                LOCALPARAMI(physicalHistoryIncludesDelta, includeDelta);
                LOCALPARAMI(physicalHistoryBins, binding.tiles, binding.pairs, binding.counter);
            }
        }

        static void invalidatetemporalhistory(int signals)
        {
            for(TemporalBuffers &buffers : histories) buffers.valid &= ~signals;
        }

        void invalidatelightinghistory(int signals)
        {
            invalidatetemporalhistory(signals);
            loopi(2) if(signals & (1 << i)) checkerboardhistory[i].valid = false;
        }

        void retainnativehistory(int signals)
        {
            histories[0].retainsignals(signals);
        }

        void cleanupscaledhistory(int stream)
        {
            histories[stream].cleanup();
        }

        void TemporalBuffers::cleanup()
        {
            releasehistoryfbos();
            releasevariance();
            filterguide.cleanup();
            for(SpatialBuffers &buffers : spatialbuffers) if(buffers.fbo[0] || buffers.failed) buffers.cleanup();
            loopi(HISTORY_COUNT) if(history[i][0] || history[i][1])
            {
                glDeleteTextures(2, history[i]);
                history[i][0] = history[i][1] = 0;
            }
            width = height = side = valid = failed = 0;
            variancefailed = previousvariance = 0;
            geometryformat = 0;
            previouscasters.clear();
            previousstaticcasters.clear();
        }

        void cleanuptemporal(bool releaseprogram)
        {
            for(TemporalBuffers &buffers : histories) buffers.cleanup();
            if(releaseprogram)
            {
                if(spatialtileprogram) glDeleteProgram_(spatialtileprogram);
                spatialtileprogram = 0;
                spatialtileattempted = false;
            }
            for(ChangePacket &packet : changepackets) if(packet.buffer) glDeleteBuffers_(1, &packet.buffer);
            changepackets.clear();
            changewords.clear();
            activepackets = changeuploadbytes = 0;
            published = {};
            previouslights.clear();
            for(CheckerboardHistory &history : checkerboardhistory) history = {};
        }

        VARFP(lightingtemporal, 0, 1, 1, {
            invalidatetemporalhistory(TEMPORAL_DIRECT);
            for(TemporalBuffers &buffers : histories)
            {
                if(!lightingtemporal && buffers.history[DIRECT_HISTORY][0]) buffers.releasehistorytextures(DIRECT_HISTORY);
                buffers.failed = 0;
            }
        });
        VARFP(skylightingtemporal, 0, 1, 1, {
            invalidatetemporalhistory(TEMPORAL_SKY);
            for(TemporalBuffers &buffers : histories)
            {
                if(!skylightingtemporal && buffers.history[SKY_HISTORY][0]) buffers.releasehistorytextures(SKY_HISTORY);
                buffers.failed = 0;
            }
        });
        VARFP(lightingtemporalframes, 1, 32, 255, invalidatetemporalhistory(TEMPORAL_DIRECT));
        VARFP(skylightingtemporalframes, 1, 64, 255, invalidatetemporalhistory(TEMPORAL_SKY));
        VARFP(lightingtemporalvalidation, 0, 1, 1, invalidatetemporalhistory(TEMPORAL_ALL));
        VAR(lightingtemporaldebug, 0, 0, 9);
        VAR(lightingtemporalsignal, 0, 0, 1);
        VAR(lightingtemporalreason, 0, 0, 15);
        void SpatialBuffers::cleanup()
        {
            glDeleteFramebuffers_(2, fbo);
            glDeleteTextures(2, radiance);
            glDeleteTextures(2, variance);
            *this = {};
        }

        bool SpatialBuffers::setup(int width, int height, bool varianceguided)
        {
            if(failed) return false;
            if(fbo[0]) return true;
            GLint previoustexture, previousfbo;
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &previoustexture);
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
            glGenTextures(2, radiance);
            if(varianceguided) glGenTextures(2, variance);
            glGenFramebuffers_(2, fbo);
            bool complete = true;
            loopi(2)
            {
                if(!radiance[i] || (varianceguided && !variance[i]) || !fbo[i])
                {
                    complete = false;
                    break;
                }
                allocaterectangle(radiance[i], GL_RGBA32F, GL_RGBA, width, height);
                allocaterectangle(variance[i], GL_R32F, GL_RED, width, height);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, fbo[i]);
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachments[0], GL_TEXTURE_RECTANGLE, radiance[i], 0);
                if(varianceguided) glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, attachments[1], GL_TEXTURE_RECTANGLE, variance[i], 0);
                glDrawBuffers_(varianceguided ? 2 : 1, attachments);
                complete &= glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            }
            glBindTexture(GL_TEXTURE_RECTANGLE, previoustexture);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
            if(!complete)
            {
                cleanup();
                failed = true;
                conoutf(CON_WARN, "Physical lighting could not allocate spatial buffers.");
            }
            return complete;
        }

        void setdenoisegeometry(int width, int height, const matrix4 &projection, bool gi)
        {
            LOCALPARAMI(physicalReconstructionSize, width, height);
            LOCALPARAMI(physicalReconstructionGI, gi);
            LOCALPARAMF(physicalVarianceClip, nearplane, float(farplane));
            LOCALPARAMF(physicalVarianceProjection, projection.c.z, projection.d.z, projection.c.w, projection.d.w);
        }

        VARFP(lightingvariance, 0, TEMPORAL_ALL, TEMPORAL_ALL, for(TemporalBuffers &buffers : histories) buffers.variancefailed = 0);
        VAR(lightingvariancedebug, 0, 0, 4);
        VARP(lightingspatial, 0, 1, 1);
        VARP(skylightingspatial, 0, 1, 1);
        VARP(lightingspatialiterations, 1, 5, 6);
        VARP(skylightingspatialiterations, 1, 5, 6);
        VAR(lightingspatialdebug, 0, 0, 4);
        VAR(lightingspatialsignal, 0, 0, 1);
        extern int lightingsky;

        void invalidatelegacyhistory(int signals)
        {
            if(!lightingtemporalvalidation) invalidatetemporalhistory(signals);
        }

        void collecttemporallights(const GPULight *statics, int staticcount, const GPULight *dynamics, int dynamiccount)
        {
            localchanges.clear();
            sunchanges.clear();
            const bool packed = (checkerboardstreams & TEMPORAL_DIRECT) != 0;
            const auto collect = [packed](const GPULight *lights, int count)
            {
                loopi(count)
                {
                    const GPULight &light = lights[i];
                    if(light.metadata[1] != SKY && (packed || (light.metadata[2] & DELTA) == 0)) currentlights.push_back(light);
                }
            };
            collect(statics, staticcount);
            collect(dynamics, dynamiccount);
            eachchange(previouslights, currentlights, [](const GPULight &light) { return light.metadata[0]; },
                       [](const GPULight *old, const GPULight *next)
            {
                if(!checkerboardhistory[0].reuse && !((histories[0].valid | histories[1].valid) & TEMPORAL_DIRECT)) return;
                if(old && next && !memcmp(old, next, sizeof(*old))) return;
                auto &regions = (old ? old->metadata[1] : next->metadata[1]) == SUN ? sunchanges : localchanges;
                const size_t first = regions.size();
                addlightregion(old);
                addlightregion(next);
                if(regions.size() == first + 2 && regions[first] == regions.back()) regions.pop_back();
            });
        }

        int temporalrequests()
        {
            if(editmode && fullbright) return 0;
            return (lightingtemporal ? TEMPORAL_DIRECT : 0) | (skylightingtemporal && lightingsky && skyactive() ? TEMPORAL_SKY : 0);
        }

        int spatialrequests()
        {
            if(editmode && fullbright) return 0;
            return (lightingspatial ? TEMPORAL_DIRECT : 0) | (skylightingspatial && lightingsky && skyactive() ? TEMPORAL_SKY : 0);
        }

        Shader *loadspatialshader(const DirectLayout &layout, bool prepared, bool threshold)
        {
            const int multisample = layout.mode != SINGLE;
            defformatstring(name, "physicallighting_spatial_%d_%d_%d", multisample, int(prepared), int(threshold));
            const char *command = "exec sauerract/config/glsl/lighting/variance.cfg; exec sauerract/config/glsl/lighting/spatial.cfg; "
                                  "physicallightspatialshader %s %d %d %d";
            Shader *shader = generateshader(name, command, name, multisample, int(prepared), int(threshold));
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadspatialdebugshader()
        {
            Shader *shader = generateshader("physicallighting_spatial_debug",
                                           "exec sauerract/config/glsl/lighting/spatialdebug.cfg; physicallightspatialdebugshader");
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadtemporalshader(const DirectLayout &layout, bool debug, bool moments)
        {
            const int mode = layout.mode == SINGLE ? 0 : layout.mode == RESOLVE ? 1 : 2;
            defformatstring(name, "physicallighting_temporal_%d_%d_%d_%d_%d", mode, layout.depthformat, lightingtemporalvalidation,
                            int(debug), int(moments));
            const char *command = "exec sauerract/config/glsl/lighting/temporal.cfg; physicallighttemporalshader %s %d %d %d %d";
            Shader *shader = generateshader(name, command, name, mode, lightingtemporalvalidation, int(debug), int(moments));
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadvarianceshader(const DirectLayout &layout, bool prepared)
        {
            const int multisample = layout.mode != SINGLE;
            defformatstring(name, "physicallighting_variance_%d_%d", multisample, int(prepared));
            const char *command = "exec sauerract/config/glsl/lighting/variance.cfg; physicallightvarianceshader %s %d %d";
            Shader *shader = generateshader(name, command, name, multisample, int(prepared));
            return shader != nullshader ? shader : nullptr;
        }

        Shader *loadvariancedebugshader()
        {
            Shader *shader = generateshader("physicallighting_variance_debug",
                                           "exec sauerract/config/glsl/lighting/variancedebug.cfg; physicallightvariancedebugshader");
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

        void beginlightinghistoryframe(int checkerboard)
        {
            activepackets = changeuploadbytes = 0;
            lightchangescollected = false;
            checkerboardstreams = checkerboard;
            loopi(2) if(!(checkerboard & (1 << i)))
                checkerboardhistory[i].valid = checkerboardhistory[i].reuse = false;
        }

        ICOMMAND(lightinghistorychangesreport, "", (),
        {
            uint64_t tests = 0;
            uint64_t suntests = 0;
            if(lightinghistoryprofile && glMemoryBarrier_ && glGetBufferSubData_)
            {
                GLint previous = 0;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                loopi(activepackets)
                {
                    const ChangePacket &packet = changepackets[i];
                    if(packet.counter < 0) continue;
                    uint counts[2] = {};
                    glBindBuffer_(GL_COPY_READ_BUFFER, packet.buffer);
                    glGetBufferSubData_(GL_COPY_READ_BUFFER, GLintptr(packet.counter*sizeof(ChangeWord)), sizeof(counts), counts);
                    tests += counts[0];
                    suntests += counts[1];
                }
                glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(previous));
                conoutf("History caster/light pair tests: %llu local, %llu sun.", static_cast<unsigned long long>(tests),
                         static_cast<unsigned long long>(suntests));
            }
            conoutf("History change uploads: %llu bytes across %llu packets.", static_cast<unsigned long long>(changeuploadbytes),
                     static_cast<unsigned long long>(activepackets));
        });

        void drawcheckerboard(Shader &program, int index, int width, int height, int samples, const Shader *visibility,
                              bool offsetreceiver, uint frame, int debug)
        {
            CheckerboardHistory &history = checkerboardhistory[index];
            if(!debug)
            {
                const HistoryLayout layout = { samples, gdepthformat, tqaa, visibility, offsetreceiver,
                                               nearplane, float(farplane), pbrroughnessscale, pbrspecularscale };
                const bool packednormal = usepacknorm();
                history.reuse = history.valid && history.frame + 1 == frame && layout == history.layout &&
                                history.nativewidth == vieww && history.nativeheight == viewh && packednormal == history.packednormal &&
                                currentview.camera.dist(history.view.camera) <= 64.0f;
                history.layout = layout;
                history.nativewidth = vieww;
                history.nativeheight = viewh;
                history.packednormal = packednormal;
                history.changes.clear();
                history.localend = history.sunend = 0;
                if(!index) appendlightchanges(history.changes, visibility != nullptr, history.localend, history.sunend);
                if(visibility) history.collectcasterchanges(history.reuse);
            }
            ChangeBinding changed;
            const bool reuse = history.reuse && (!debug || debug >= 4) &&
                               changed.bind(history.changes, history.sunend, !index && visibility, true);
            program.set();
            LOCALPARAMI(physicalCheckerboard, frame & 1u, reuse, index, debug);
            LOCALPARAMI(physicalLightingSize, width, height);
            LOCALPARAMF(physicalCheckerboardFar, float(farplane));
            LOCALPARAMF(physicalMaterialScale, pbrroughnessscale, pbrspecularscale);
            LOCALPARAM(physicalCurrentWorld, currentview.world);
            if(!debug)
            {
                const LightStorage storage = lightstorage();
                LOCALPARAMI(physicalCheckerboardSamples, index == 0 ? storage.samplemap : 0, storage.sampletiles, storage.previoussampletiles);
                LOCALPARAMI(physicalLocalGrid, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE, storage.localgridbase);
            }
            if(reuse)
            {
                const bool stationary = currentview.camera == history.view.camera && samematrix(currentview.rotation, history.view.rotation) &&
                                        samematrix(currentview.unjittered, history.view.unjittered);
                LOCALPARAMI(physicalCheckerboardStationary, stationary);
                LOCALPARAM(physicalPreviousWorld, history.view.world);
                LOCALPARAM(physicalPreviousProjection, history.view.viewprojection);
                bindhistorychanges(history.localend, history.sunend, int(history.changes.size()), visibility != nullptr, true, changed);
            }
            const auto pass = debug ? profiling::PHYSICAL_SIGNAL_DEBUG :
                              index ? profiling::PHYSICAL_SKY_CHECKERBOARD_RECONSTRUCT : profiling::PHYSICAL_DIRECT_CHECKERBOARD_RECONSTRUCT;
            profiling::Scope timer(pass);
            screenquad();
        }

        void finishcheckerboard(int index, uint frame)
        {
            CheckerboardHistory &history = checkerboardhistory[index];
            history.view = currentview;
            history.frame = frame;
            history.valid = true;
        }

        TemporalOutput TemporalBuffers::reconstruct(Shader &program, Shader *variance, Shader *spatial, int samples, int signals,
                                                     const Shader *visibility, bool offsetreceiver, LightingStatistics demand,
                                                     SpatialOutput &filtered, int w, int h, int stream)
        {
            if(width != w || height != h || vieww != nativewidth || viewh != nativeheight)
            {
                cleanup();
                width = w;
                height = h;
                nativewidth = vieww;
                nativeheight = viewh;
            }
            const GLenum format = lightingtemporaldebug ? GL_RGBA32F : lightingtemporalvalidation ? GL_RG32F : GL_R32F;
            if(geometryformat != format)
            {
                if(history[GEOMETRY_HISTORY][0]) releasehistorytextures(GEOMETRY_HISTORY);
                geometryformat = format;
                failed = 0;
                valid = 0;
            }
            if(failed != signals) failed = 0;
            if(failed == signals || width <= 0 || height <= 0)
            {
                valid = 0;
                return {};
            }
            const HistoryLayout current = { samples, gdepthformat, tqaa, visibility, offsetreceiver,
                                            nearplane, float(farplane), pbrroughnessscale, pbrspecularscale };
            if(!(current == previouslayout) || (valid && currentview.camera.dist(previousview.camera) > 64.0f)) valid = 0;
            const int accumulation = signals & temporalrequests();
            valid &= accumulation;

            GLint previousfbo;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousfbo);
            const int spatialrequested = spatial ? signals & spatialrequests() : 0;
            const int moments = signals & demand.moments;
            const int varianceoutputs = variance ? signals & demand.variance : 0;
            const int requested = moments | (varianceoutputs << 2);
            if(variancefailed != requested) variancefailed = 0;
            int statistics = variancefailed ? 0 : moments;
            int variancesignals = statistics & varianceoutputs;
            retainmoments(statistics);
            if(statistics && ((variancesignals && !setupvariance(variancesignals, previousfbo)) ||
                              !setuphistory(signals | (statistics << DIRECT_MOMENTS), previousfbo)))
            {
                variancefailed = requested;
                statistics = variancesignals = 0;
                retainmoments(0);
                conoutf(CON_WARN, "Physical lighting could not allocate variance buffers. Using temporal lighting without variance.");
            }
            if(!variancesignals) releasevariance();
            if(!setuphistory(signals | (statistics << DIRECT_MOMENTS), previousfbo))
            {
                cleanup();
                width = w;
                height = h;
                nativewidth = vieww;
                nativeheight = viewh;
                geometryformat = format;
                failed = signals;
                conoutf(CON_WARN, "Physical lighting could not allocate temporal history. Using raw signals.");
                return {};
            }
            // A new moment stream starts with the same sample and frame count as its lighting stream.
            valid &= ~(statistics & ~previousvariance);
            previousvariance = statistics;
            int seeds = 0;
            loopi(2)
            {
                const int signal = 1 << i;
                SpatialBuffers &buffers = spatialbuffers[i];
                if(!(spatialrequested & variancesignals & signal))
                {
                    if(buffers.fbo[0] || buffers.failed) buffers.cleanup();
                }
                else if(buffers.setup(width, height)) seeds |= signal;
            }

            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, historyfbos[side]);
            const double firstdraw = shadercompileprofile ? beginshaderfirstdraw(program) : 0;
            {
                ChangeBinding changed;
                int localend = 0, sunend = 0;
                const bool includeDelta = stream == TEMPORAL_DIRECT && (checkerboardstreams & TEMPORAL_DIRECT) != 0;
                if(lightingtemporalvalidation && accumulation)
                {
                    changes.clear();
                    if(accumulation & TEMPORAL_DIRECT)
                    {
                        appendlightchanges(changes, visibility != nullptr, localend, sunend);
                    }
                    collectcasterchanges(valid != 0);
                    if(!valid || !changed.bind(changes, sunend, (valid & TEMPORAL_DIRECT) && visibility, includeDelta))
                    {
                        valid = 0;
                        changes.clear();
                        localend = sunend = 0;
                    }
                }
                const HistoryTextures textures(history, side ^ 1, valid, valid & statistics);
                program.set();
                LOCALPARAMI(physicalTemporalSettings, signals, valid, lightingtemporalframes, skylightingtemporalframes);
                LOCALPARAMI(physicalTemporalSamples, samples);
                LOCALPARAMI(physicalReducedStream, stream);
                LOCALPARAMI(physicalReconstructionSize, width, height);
                LOCALPARAMI(physicalVarianceSignals, statistics);
                LOCALPARAM(physicalCurrentWorld, currentview.world);
                if(lightingtemporalvalidation)
                {
                    bindhistorychanges(localend, sunend, int(changes.size()), visibility != nullptr, includeDelta, changed);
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
                profiling::Scope timer(stream == TEMPORAL_DIRECT ? profiling::PHYSICAL_DIRECT_TEMPORAL :
                                       stream == TEMPORAL_SKY ? profiling::PHYSICAL_SKY_TEMPORAL : profiling::PHYSICAL_TEMPORAL);
                screenquad();
            }
            if(firstdraw) endshaderfirstdraw(program, firstdraw);

            if(variancesignals)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, variancefbo);
                const bool changedseeds = varianceseeds != seeds;
                setvarianceseeds(seeds);
                if(seeds && changedseeds && glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                {
                    setvarianceseeds(0);
                    loopi(2) if(seeds & (1 << i))
                    {
                        spatialbuffers[i].cleanup();
                        spatialbuffers[i].failed = true;
                    }
                    seeds = 0;
                    conoutf(CON_WARN, "Physical lighting could not attach spatial variance outputs.");
                }
            }

            GLuint preparedguide = 0, tileprogram = 0;
            Shader *preparedspatial = nullptr, *thresholdspatial = nullptr;
            if(!seeds || !lightingfiltertraffic) filterguide.cleanup();
            else if(hwtexunits >= 14 && fullfilterviewport(width, height))
            {
                const DirectLayout filterlayout = { samples ? RESOLVE : SINGLE, gdepthformat, usepacknorm() };
                Shader *guide = loadfilterguideshader(samples != 0);
                Shader *guidevariance = loadvarianceshader(filterlayout, true);
                preparedspatial = loadspatialshader(filterlayout, true);
                if(guide && guidevariance && preparedspatial && filterguide.setup(width, height, variancefbo))
                {
                    const HistoryTextures textures(history, side, signals, 0);
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, filterguide.fbo);
                    guide->set();
                    setdenoisegeometry(width, height, currentview.projection);
                    {
                        profiling::Scope timer(profiling::PHYSICAL_FILTER_GUIDE);
                        screenquad();
                    }
                    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, variancefbo);
                    preparedguide = filterguide.texture;
                    variance = guidevariance;
                    const bool secondstep = ((seeds & TEMPORAL_DIRECT) && lightingspatialiterations > 1) ||
                                            ((seeds & TEMPORAL_SKY) && skylightingspatialiterations > 1);
                    if(lightingfiltertraffic >= 2 && secondstep && hwtexunits >= 15 && glDispatchCompute_ && glBindImageTexture_ &&
                       glMemoryBarrier_)
                    {
                        thresholdspatial = loadspatialshader(filterlayout, true, true);
                        if(thresholdspatial) tileprogram = loadspatialtileprogram();
                    }
                }
                else preparedspatial = nullptr;
            }
            if(!tileprogram) filterguide.releasethreshold();
            const ScopedFilterTexture guidebinding(13, preparedguide);

            if(variancesignals)
            {
                const HistoryTextures textures(history, side, signals, variancesignals);
                const double variancefirstdraw = shadercompileprofile ? beginshaderfirstdraw(*variance) : 0;
                {
                    variance->set();
                    LOCALPARAMI(physicalVarianceSignals, variancesignals);
                    LOCALPARAMI(physicalSpatialSeeds, seeds);
                    setdenoisegeometry(width, height, currentview.projection);
                    profiling::Scope timer(stream == TEMPORAL_DIRECT ? profiling::PHYSICAL_DIRECT_VARIANCE :
                                           stream == TEMPORAL_SKY ? profiling::PHYSICAL_SKY_VARIANCE : profiling::PHYSICAL_VARIANCE);
                    screenquad();
                }
                if(variancefirstdraw) endshaderfirstdraw(*variance, variancefirstdraw);
            }

            filtered.inputstatistics = variancesignals;
            if(seeds & TEMPORAL_DIRECT)
                filterspatial(*spatial, preparedspatial, thresholdspatial, tileprogram, history[GEOMETRY_HISTORY][side], variancesignals,
                              0, lightingspatialiterations, filtered);
            if(seeds & TEMPORAL_SKY)
                filterspatial(*spatial, preparedspatial, thresholdspatial, tileprogram, history[GEOMETRY_HISTORY][side], variancesignals,
                              1, skylightingspatialiterations, filtered);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, previousfbo);
            const TemporalOutput output =
            {
                signals & TEMPORAL_DIRECT ? history[DIRECT_HISTORY][side] : 0,
                signals & TEMPORAL_SKY ? history[SKY_HISTORY][side] : 0,
                history[GEOMETRY_HISTORY][side],
                { statistics & TEMPORAL_DIRECT ? history[DIRECT_MOMENTS][side] : 0, statistics & TEMPORAL_SKY ? history[SKY_MOMENTS][side] : 0 },
                variancesignals ? variancetexture : 0
            };
            previousview = currentview;
            previouslayout = current;
            valid = accumulation;
            side ^= 1;
            return output;
        }

        TemporalOutput reconstructlighting(Shader &program, Shader *variance, Shader *spatial, int samples, int signals,
                                           const Shader *visibility, bool offsetreceiver, LightingStatistics statistics, SpatialOutput &filtered,
                                           int w, int h, int stream)
        {
            return histories[stream].reconstruct(program, variance, spatial, samples, signals, visibility, offsetreceiver, statistics, filtered,
                                                 w ? w : vieww, h ? h : viewh, stream);
        }
    }
}
