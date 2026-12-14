#include "../../engine/engine.h"
#include "../profiler.h"
#include "lighting.h"
#include "baking/lightmap.h"
#include "lights.h"

#include <algorithm>
#include <cstddef>
#include <inttypes.h>
#include <limits>
#include <vector>

namespace renderer
{
    namespace lighting
    {
        static_assert(sizeof(GPULight) == 112 && alignof(GPULight) == 16 &&
                      offsetof(GPULight, positionRange) == 0 && offsetof(GPULight, directionOuter) == 16 &&
                      offsetof(GPULight, colorIntensity) == 32 && offsetof(GPULight, shapeInner) == 48 &&
                      offsetof(GPULight, orientation) == 64 && offsetof(GPULight, metadata) == 80 &&
                      offsetof(GPULight, localAttenuation) == 96, "Invalid std430 GPULight layout");

        namespace
        {
            enum : uint32_t { SECONDARY_ID = 1u << 30 };

            struct LightBuffer
            {
                std::vector<GPULight> records;
                std::vector<size_t> dirty;
                GLuint name = 0;
                size_t capacity = 0;
                uint64_t submitted = 0;
                uint revision = 0;

                void write(size_t slot, const GPULight &light)
                {
                    if(slot == records.size()) records.push_back(light);
                    else
                    {
                        if(memcmp(&records[slot], &light, sizeof(light)) == 0) return;
                        records[slot] = light;
                    }
                    dirty.push_back(slot);
                    ++revision;
                }

                void trim(size_t count)
                {
                    if(records.size() != count) ++revision;
                    records.resize(count);
                    dirty.erase(std::remove_if(dirty.begin(), dirty.end(), [count](size_t slot) { return slot >= count; }), dirty.end());
                }

                bool pending() const
                {
                    return !name || !capacity || !dirty.empty();
                }

                void release()
                {
                    if(name) glDeleteBuffers_(1, &name);
                    name = 0;
                    capacity = 0;
                    submitted = 0;
                    if(!records.empty()) ++revision;
                    records.clear();
                    dirty.clear();
                }
            };

            struct MapLight
            {
                uint32_t id = 0;
                int first = -1, count = 0;
                bool queued = false;
            };

            struct FrameStats
            {
                size_t modified = 0, uploaded = 0;
                double collection = 0, sync = 0;
            };

            LightBuffer staticlights, dynamiclights;
            LightStorage storage;
            FrameStats stats;
            std::vector<MapLight> maplights;
            std::vector<int> edited, animated;
            int directstoragecapability;
            size_t blockcapacity, staticlocals, dynamiccount;
            int sunslot = -1;
            bool sunactive;
            bool rescan = true;
            uint32_t mapid = SKY_LIGHT_ID;

            double elapsedmillis(Uint64 start, Uint64 end)
            {
                return 1000.0*double(end - start)/SDL_GetPerformanceFrequency();
            }

            void setvalues(float (&values)[4], const vec &xyz, float w = 0)
            {
                values[0] = xyz.x;
                values[1] = xyz.y;
                values[2] = xyz.z;
                values[3] = w;
            }

            uint32_t legacyflags(int flags)
            {
                uint32_t result = 0;
                if(!(flags & L_NOSHADOW)) result |= SHADOW;
                if((result & SHADOW) && !(flags & L_NODYNSHADOW)) result |= DYNAMIC_SHADOW;
                if(flags & L_VOLUMETRIC) result |= VOLUMETRIC;
                if(!(flags & L_NOSPEC)) result |= SPECULAR;
                if((result & SHADOW) && (flags & L_SMALPHA)) result |= COLORED_SHADOW;
                return result;
            }

            float legacyintensity(LightType type, float scale)
            {
                // Match half-strength Legacy diffuse at half the editor's default light range (128 units).
                constexpr float referenceDistance = 64.0f;
                if(type == POINT || type == SPHERE || type == SPOT || type == DISK || type == RECTANGLE)
                    return max(scale, 0.0f)*(0.5f*PI*referenceDistance*referenceDistance);
                if(type == SUN) return max(scale, 0.0f)*PI;
                // Sky and legacy capsules carry radiance multipliers.
                return max(scale, 0.0f);
            }

            void setlocalrange(GPULight &light, const vec &position, float range)
            {
                setvalues(light.positionRange, position, range);
                light.shapeInner[2] = range > 0 ? 1.0f/max(range*range, 1e-8f) : 0.0f;
            }

            bool animatedlight(const extentity &e)
            {
                const lightanimation &a = e.animation;
                return (a.flickeramp > 0 && a.flickerfrequency > 0) || (a.offsetamp > 0 && a.offsetfrequency > 0) ||
                       a.blinkfrequency > 0 || a.sineperiod > 0;
            }

            int maplightcount(const extentity &e)
            {
                if(e.type != ET_LIGHT) return 0;
                return e.secondary.radius > 0 ? 2 : 1;
            }

            void writemaplight(LightBuffer &buffer, size_t slot, const extentity &e, uint32_t id, bool moving)
            {
                const animatedlightstate state = evaluatelight(e, lastmillis);
                const GPULight primary = makemaplight(e, id, state.o, state.intensity, moving);
                const float range = primary.positionRange[3];
                const bool hassecondary = e.secondary.radius > 0;
                buffer.write(slot, primary);
                if(hassecondary)
                {
                    GPULight secondary = primary;
                    const vec tint = bvec::hexcolor(e.secondary.color).tocolor();
                    secondary.metadata[0] |= SECONDARY_ID;
                    secondary.metadata[2] = (secondary.metadata[2] & ~(ENABLED | HAS_SECONDARY | UNBOUNDED)) | SECONDARY;
                    setlocalrange(secondary, state.o, (primary.metadata[2] & UNBOUNDED) ? e.secondary.radius : min(e.secondary.radius, range));
                    setvalues(secondary.colorIntensity, tint, primary.colorIntensity[3]);
                    if(range > 0 && secondary.positionRange[3] > 0 && state.intensity > 0 && !tint.iszero()) secondary.metadata[2] |= ENABLED;
                    buffer.write(slot + 1, secondary);
                }
            }

            void scanmaplights(const vector<extentity *> &entities)
            {
                maplights.resize(entities.length());
                animated.clear();
                staticlocals = 0;
                loopv(entities)
                {
                    const extentity &e = *entities[i];
                    MapLight &entry = maplights[i];
                    entry.first = -1;
                    entry.count = maplightcount(e);
                    entry.queued = false;
                    if(!entry.count) { entry.id = 0; continue; }
                    if(!entry.id) entry.id = ++mapid;
                    if(animatedlight(e)) animated.push_back(i);
                    else
                    {
                        entry.first = int(staticlocals);
                        writemaplight(staticlights, staticlocals, e, entry.id, false);
                        staticlocals += entry.count;
                    }
                }
                edited.clear();
                rescan = false;
            }

            void updatemaplights(const vector<extentity *> &entities)
            {
                if(!rescan) for(int index : edited)
                {
                    const extentity &e = *entities[index];
                    MapLight &entry = maplights[index];
                    const int count = maplightcount(e);
                    if(entry.count != count || (count && ((entry.first < 0) != animatedlight(e) || !entry.id)))
                    {
                        rescan = true;
                        break;
                    }
                    if(entry.first >= 0) writemaplight(staticlights, entry.first, e, entry.id, false);
                    entry.queued = false;
                }
                if(rescan) scanmaplights(entities);
                edited.clear();
            }

            void updatesceneemitters()
            {
                size_t slot = staticlocals;
                GPULight sun;
                sunslot = -1;
                sunactive = false;
                if(mapsun(sun))
                {
                    sunslot = int(slot);
                    sunactive = (sun.metadata[2] & ENABLED) != 0;
                    staticlights.write(slot++, sun);
                }

                GPULight sky;
                if(updatesky(sunactive, sky)) staticlights.write(slot++, sky);
                staticlights.trim(slot);
            }

            bool upload(LightBuffer &buffer)
            {
                if(!buffer.pending()) return true;
                std::sort(buffer.dirty.begin(), buffer.dirty.end());
                buffer.dirty.erase(std::unique(buffer.dirty.begin(), buffer.dirty.end()), buffer.dirty.end());
                stats.modified += buffer.dirty.size();
                if(!buffer.name)
                {
                    glGenBuffers_(1, &buffer.name);
                    if(!buffer.name) return false;
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer.name);
                const size_t count = buffer.records.size();
                size_t submitted = 0;
                if(!buffer.capacity || count > buffer.capacity)
                {
                    size_t capacity = max(size_t(1), buffer.capacity);
                    while(capacity < count) capacity += min(capacity, blockcapacity - capacity);
                    glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(capacity*sizeof(GPULight)), NULL, GL_DYNAMIC_DRAW);
                    if(glGetError() != GL_NO_ERROR) return false;
                    if(count) glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(count*sizeof(GPULight)), buffer.records.data());
                    if(glGetError() != GL_NO_ERROR)
                    {
                        buffer.capacity = 0;
                        return false;
                    }
                    buffer.capacity = capacity;
                    submitted = count*sizeof(GPULight);
                }
                else
                {
                    for(size_t i = 0; i < buffer.dirty.size();)
                    {
                        const size_t first = buffer.dirty[i++];
                        size_t end = first + 1;
                        while(i < buffer.dirty.size() && buffer.dirty[i] == end) { ++i; ++end; }
                        const size_t bytes = (end - first)*sizeof(GPULight);
                        glBufferSubData_(GL_SHADER_STORAGE_BUFFER, GLintptr(first*sizeof(GPULight)), GLsizeiptr(bytes),
                                         buffer.records.data() + first);
                        submitted += bytes;
                    }
                }
                if(glGetError() != GL_NO_ERROR) return false;
                buffer.dirty.clear();
                buffer.submitted += submitted;
                stats.uploaded += submitted;
                return true;
            }
        }

        GPULight makelight(uint32_t id, LightType type, uint32_t flags, const vec &color, float intensity)
        {
            GPULight light = {};
            light.metadata[0] = id;
            light.metadata[1] = type;
            light.metadata[2] = flags;
            const LightType intensitytype = (flags & POINT_RT) || ((flags & DELTA) && type != SUN) ? POINT : type;
            setvalues(light.colorIntensity, color, legacyintensity(intensitytype, intensity));
            const float authored = max(intensity, 0.0f);
            memcpy(&light.metadata[3], &authored, sizeof(authored));
            light.orientation[3] = 1;
            return light;
        }

        GPULight makemaplight(const extentity &e, uint32_t id, const vec &position, float intensity, bool moving)
        {
            const bool spotlight = mapspot(e);
            LightType type = spotlight ? SPOT : POINT;
            if(!spotlight) switch(e.emitter.type)
            {
                case LIGHT_SPHERE: type = SPHERE; break;
                case LIGHT_DISK: type = DISK; break;
                case LIGHT_RECTANGLE: type = RECTANGLE; break;
                case LIGHT_CAPSULE: type = CAPSULE; break;
            }

            uint32_t properties = legacyflags(e.attr5);
            if(moving) properties |= DYNAMIC;
            if(!(e.flags & EF_NOVIS)) properties |= VISIBLE;
            const float range = max(float(e.attr1), 0.0f);
            const vec color = vec(e.attr2, e.attr3, e.attr4).max(0).div(255);
            const bool point = mappoint(e), area = maparea(e);
            const float emissionradius = spotlight ? spotemissionradius(e) : point ? pointemissionradius(e) : 0;
            if(spotlight) properties |= SPOT_RT;
            if(point) properties |= POINT_RT;
            if(area || (point && emissionradius > 0)) properties |= AREA_RT;
            const bool sized = point || spotlight ? emissionradius > 0 : area || (type == CAPSULE && e.emitter.radius > 0);
            GPULight primary = makelight(id, type, properties | (sized ? 0u : uint32_t(DELTA)), color, intensity);
            setlocalrange(primary, position, range);
            const float core = e.attenuation.mindistance/(range > 0 ? range : 1.0f);
            setvalues(primary.localAttenuation, vec(e.attenuation.exponent, core, e.attenuation.edge), e.attenuation.enabled);
            const bool hassecondary = e.secondary.radius > 0;
            if(hassecondary) primary.metadata[2] |= HAS_SECONDARY;
            if(intensity > 0 && (!color.iszero() || hassecondary) && (area || (type != DISK && type != RECTANGLE)))
            {
                if(range > 0) primary.metadata[2] |= ENABLED;
                // Zero in Sauerbraten means unlimited reach. Keep the existing bake eligibility.
                else if(e.attr1 == 0) primary.metadata[2] |= UNBOUNDED;
            }
            if(spotlight) setspotcone(primary, vec(e.attached->o).sub(position), e.attached->attr1);
            if(point || spotlight) primary.shapeInner[0] = emissionradius;
            else if(area) setareashape(primary, e.emitter);
            else if(type == CAPSULE)
            {
                const lightshape &shape = e.emitter;
                primary.shapeInner[0] = shape.radius;
                primary.shapeInner[1] = shape.width;
                const quat rotation = quat(vec(0, 0, 1), shape.yaw*RAD).mul(quat(vec(0, 1, 0), shape.pitch*RAD))
                                                                    .mul(quat(vec(1, 0, 0), shape.roll*RAD));
                setvalues(primary.orientation, vec(rotation), rotation.w);
            }
            return primary;
        }

        bool bakelightstoragesupported()
        {
            if(blockcapacity) return true;
            if(glslversion < 430 || !hasSSBO || !glGetInteger64v_ || !glBindBufferBase_ || !glBufferSubData_ ||
               !glBindBuffer_ || !glGenBuffers_ || !glDeleteBuffers_ || !glBufferData_) return false;
            GLint bindings = 0;
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
            if(bindings <= STATIC_LIGHT_BINDING) return false;
            GLint64 bytes = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &bytes);
            if(bytes < GLint64(sizeof(GPULight))) return false;
            blockcapacity = size_t(min(bytes, GLint64(std::numeric_limits<GLsizeiptr>::max())))/sizeof(GPULight);
            return true;
        }

        bool lightstoragesupported()
        {
            if(directstoragecapability) return directstoragecapability > 0;
            if(glcomputeversion < 430 || !bakelightstoragesupported()) return false;
            GLint bindings = 0, fragment = 0, compute = 0;
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
            glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &fragment);
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &compute);
            directstoragecapability = bindings > LOCAL_LIGHT_GRID_BINDING && fragment >= 3 && compute >= 2 ? 1 : -1;
            return directstoragecapability > 0;
        }

        void adddynamiclight(uint32_t id, const vec &position, float range, const vec &color, const vec &direction, int spot, int flags)
        {
            const vec tint = vec(color).max(0);
            GPULight light = makelight(id, spot > 0 ? SPOT : POINT, legacyflags(flags) | DYNAMIC | VISIBLE | DELTA, tint, 1);
            setlocalrange(light, position, max(range, 0.0f));
            if(range > 0 && !tint.iszero()) light.metadata[2] |= ENABLED;
            if(spot > 0) setspotcone(light, direction, spot);
            dynamiclights.write(dynamiccount++, light);
        }

        int collectlightstorage(bool direct)
        {
            stats = {};
            const Uint64 start = SDL_GetPerformanceCounter();
            const vector<extentity *> &entities = entities::getents();
            updatemaplights(entities);
            updatesceneemitters();
            dynamiccount = 0;
            if(direct)
            {
                for(int index : animated)
                {
                    const MapLight &entry = maplights[index];
                    writemaplight(dynamiclights, dynamiccount, *entities[index], entry.id, true);
                    dynamiccount += entry.count;
                }
                collectdynamiclights();
                dynamiclights.trim(dynamiccount);
            }
            storage = { staticlights.name, dynamiclights.name, skytexture(), 0, int(staticlights.records.size()),
                        dynamiccount, sunslot, 0, sunactive, false, false, false, 0, 0, 0, 0, 0, 0 };
            if(direct) collectlocalbounds(staticlights.records.data(), dynamiclights.records.data(), storage);
            const Uint64 collected = SDL_GetPerformanceCounter();
            stats.collection = elapsedmillis(start, collected);
            profiling::record(profiling::track(profiling::LIGHT_COLLECTION_CPU), profiling::LIGHT_COLLECTION_CPU, stats.collection);
            return storage.directdemand;
        }

        bool synclightstorage(int samplewidth, int sampleheight, bool checkerboard, bool direct)
        {
            if(!(direct ? lightstoragesupported() : bakelightstoragesupported())) return false;
            if(staticlights.records.size() > blockcapacity || (direct && dynamiclights.records.size() > blockcapacity))
            {
                if(direct)
                    conoutf(CON_WARN, "Physical light storage exceeds the GPU shader storage block limit (%" PRIu64 " static, %" PRIu64
                            " dynamic, %" PRIu64 " per block). Using Legacy lighting.", uint64_t(staticlights.records.size()),
                            uint64_t(dynamiclights.records.size()), uint64_t(blockcapacity));
                else
                    conoutf(CON_WARN, "Bake light storage exceeds the GPU shader storage block limit (%" PRIu64 " static, %" PRIu64 " per block).",
                            uint64_t(staticlights.records.size()), uint64_t(blockcapacity));
                return false;
            }
            const Uint64 start = SDL_GetPerformanceCounter();
            bool uploaded;
            {
                profiling::Scope timer(profiling::LIGHT_UPLOAD);
                for(GLenum error; (error = glGetError()) != GL_NO_ERROR;) if(glerr) glerror(__FILE__, __LINE__, error);
                GLint previous = 0;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
                uploaded = upload(staticlights) && (!direct || upload(dynamiclights));
                if(uploaded)
                {
                    storage.staticbuffer = staticlights.name;
                    if(direct)
                    {
                        storage.dynamicbuffer = dynamiclights.name;
                        const uint32_t sunflags = storage.sunactive ? staticlights.records[storage.sunslot].metadata[2] : 0;
                        uploaded = buildlocalgrid(storage, sunflags, samplewidth, sampleheight, checkerboard);
                    }
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            }
            stats.sync = elapsedmillis(start, SDL_GetPerformanceCounter());
            profiling::record(profiling::track(profiling::LIGHT_UPLOAD_CPU), profiling::LIGHT_UPLOAD_CPU, stats.sync);
            if(uploaded) return true;
            conoutf(CON_WARN, direct ? "Could not upload Physical light storage. Using Legacy lighting." :
                                        "Could not upload bake light storage.");
            return false;
        }

        LightStorage lightstorage()
        {
            return storage;
        }

        const GPULight &storedlight(int slot)
        {
            return slot < storage.staticcount ? staticlights.records[slot] : dynamiclights.records[slot - storage.staticcount];
        }

        void lightstoragerevisions(unsigned int &statics, unsigned int &dynamics)
        {
            statics = staticlights.revision;
            dynamics = dynamiclights.revision;
        }

        void snapshottemporallights()
        {
            collecttemporallights(staticlights.records.data(), int(staticlights.records.size()),
                                  dynamiclights.records.data(), int(dynamiclights.records.size()));
        }

        void releaselightstorage(bool releasebakeresources)
        {
            dynamiclights.release();
            releaselocalgrid();
            storage = {};
            stats = {};
            dynamiccount = 0;
            rescan = true;
            if(releasebakeresources)
            {
                staticlights.release();
                staticlocals = blockcapacity = 0;
                sunslot = -1;
                sunactive = false;
                directstoragecapability = 0;
            }
        }

        void clearmaplights()
        {
            edited.clear();
            animated.clear();
            maplights.clear();
            mapid = SKY_LIGHT_ID;
            rescan = true;
            resetdynamiclightcollection();
        }

        void maplightschanged()
        {
            baking::marklightmapsdirty(false);
            rescan = true;
            invalidatelegacyhistory(TEMPORAL_DIRECT);
        }

        void maplightchanged(int entity, bool identitychanged)
        {
            if(entity < 0) return;
            baking::marklightmapsdirty(false);
            invalidatelegacyhistory(TEMPORAL_DIRECT);
            if(size_t(entity) >= maplights.size()) { rescan = true; return; }
            MapLight &entry = maplights[entity];
            if(identitychanged) entry.id = 0;
            if(rescan || entry.queued) return;
            edited.push_back(entity);
            entry.queued = true;
        }

        void mapspotchanged(extentity *light)
        {
            if(light && light->type == ET_LIGHT) maplightchanged(entities::getents().find(light));
        }

        static void lightingstats()
        {
            const char *names[] = { "sun", "point", "spot", "sphere", "disk", "rectangle", "sky", "capsule" };
            static_assert(sizeof(names)/sizeof(names[0]) == LIGHT_TYPE_COUNT, "Missing light type name");
            size_t counts[LIGHT_TYPE_COUNT] = {};
            uint64_t points = 0, spots = 0, spheres = 0, disks = 0, rectangles = 0;
            for(const LightBuffer *buffer : { &staticlights, &dynamiclights }) for(const GPULight &light : buffer->records)
            {
                ++counts[light.metadata[1]];
                if((light.metadata[2] & (POINT_RT | SECONDARY)) == POINT_RT) ++points;
                if((light.metadata[2] & (SPOT_RT | SECONDARY)) == SPOT_RT) ++spots;
                if((light.metadata[2] & (AREA_RT | SECONDARY)) == AREA_RT)
                {
                    if(light.metadata[1] == DISK) ++disks;
                    else if(light.metadata[1] == RECTANGLE) ++rectangles;
                    else ++spheres;
                }
            }
            const uint64_t staticcount = staticlights.records.size(), dynamiccount = dynamiclights.records.size();
            conoutf("Lighting: %" PRIu64 " registered (%" PRIu64 " static, %" PRIu64 " dynamic)",
                    staticcount + dynamiccount, staticcount, dynamiccount);
            loopi(LIGHT_TYPE_COUNT) conoutf("  %s: %" PRIu64, names[i], uint64_t(counts[i]));
            conoutf("Registered Point Lights: %" PRIu64, points);
            conoutf("Registered Spotlights: %" PRIu64, spots);
            conoutf("Registered area emitters: %" PRIu64 " sphere, %" PRIu64 " disk, %" PRIu64 " rectangle", spheres, disks, rectangles);
            const uint64_t staticcapacity = staticlights.capacity, dynamiccapacity = dynamiclights.capacity;
            conoutf("Lighting SSBOs: %" PRIu64 " static + %" PRIu64 " dynamic slots, %" PRIu64 " bytes allocated",
                    staticcapacity, dynamiccapacity, (staticcapacity + dynamiccapacity)*sizeof(GPULight));
            conoutf("Lighting last frame: %" PRIu64 " modified records, %" PRIu64 " bytes uploaded, %.3f ms collection, %.3f ms upload submission",
                    uint64_t(stats.modified), uint64_t(stats.uploaded), stats.collection, stats.sync);
            conoutf("Lighting bytes uploaded since activation: %" PRIu64 " static, %" PRIu64 " dynamic",
                    staticlights.submitted, dynamiclights.submitted);
        }
        COMMAND(lightingstats, "");
    }
}
