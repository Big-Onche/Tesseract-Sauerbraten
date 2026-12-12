#include "../../engine/engine.h"
#include "lights.h"
#include "../profiler.h"
#include "../raytracing/raytracing.h"
#include "lighting.h"
#include "probes/probes.h"
#include "gi/gi.h"
#include "baking/lightmap.h"

#include <memory>
#include <vector>

extern bvec skyboxcolour;

namespace renderer
{
    namespace lighting
    {
        static void authoredskychanged()
        {
            baking::marklightmapsdirty();
            invalidatelightinghistory(TEMPORAL_SKY);
        }

        VARFP(lightingsky, 0, 1, 1, authoredskychanged());
        VARFP(lightingskyvisibility, 0, 1, 1, invalidatelightinghistory(TEMPORAL_SKY));
        // Static, dynamic, both. Visibility zero selects the unoccluded reference.
        VARFP(lightingskymask, 1, 3, 3, invalidatelightinghistory(TEMPORAL_SKY));
        FVARFP(lightingskyintensity, 0, 1, 1024, authoredskychanged());
        VARFP(lightingskysamples, 1, 1, 256, invalidatelightinghistory(TEMPORAL_SKY));
        FVARF(lightingskyconstant, 0, 0, 1024, authoredskychanged());
        ICOMMAND(skylightingsamples, "iN", (int *samples, int *numargs),
        {
            if(*numargs > 0) setvar("lightingskysamples", *samples);
            if(!*numargs) conoutf("skylightingsamples = %d", lightingskysamples);
            intret(lightingskysamples);
        });
        // Uniform hemisphere, cubemap alias table, cosine hemisphere.
        VARFP(lightingskyimportance, 0, 1, 2, invalidatelightinghistory(TEMPORAL_SKY));
        VARFP(lightingskydistributionres, 8, 64, 256, invalidatelightinghistory(TEMPORAL_SKY));
        VAR(lightingskydebug, 0, 0, 21);

        // Optional lighting-only linear HDR faces in the same orientation as drawenvbox.
        SVARFR(lightingskyhdr, "", authoredskychanged());
        FVARFR(lightingskysolyaw, -360, 0, 360, authoredskychanged());
        FVARFR(lightingskysolpitch, -90, 0, 90, authoredskychanged());
        FVARFR(lightingskysolradius, 0, 0, 45, authoredskychanged());

        namespace
        {
            constexpr int radiancesize = 128, skybinding = 7, countercount = 8;
            constexpr double uniformfraction = 0.01;
            constexpr float maxradiance = 1e28f;

            struct Alias
            {
                float threshold;
                uint32_t alternate;
                float probability;
            };
            static_assert(sizeof(Alias) == 12 && sizeof(vec) == 12, "Invalid physical sky upload layout");

            struct Sky
            {
                GLuint texture = 0, distribution = 0, atmosphere = 0;
                GLuint faces[6] = {};
                std::vector<vec> radiance;
                std::vector<Alias> aliases;
                size_t capacity = 0;
                int resolution = 0;
                uint32_t revision = 0, updates = 0, atmosphererevision = 0;
                bool enabled = false, available = false, sourcechecked = false, explicitHDR = false, backdrop = false;
                string hdr = {};
                bvec tintbytes = bvec(0, 0, 0);
                vec tint = vec(0), chroma = vec(0), solar = vec(0), radiancepeak = vec(0);
                float intensity = 0, solarcos = 1, constant = 0;
                vec atmospheredirection = vec(0);
                float temporalrotation = 0, temporalframes = 255;
            } sky;

            float linear(float s)
            {
                return s <= 0.04045f ? s/12.92f : powf((s + 0.055f)/1.055f, 2.4f);
            }

            float hdrvalue(uint32_t bits, double scale)
            {
                // Inspect IEEE bits before using floats, including in fast-math builds.
                if(bits >= 0x7f800000u) return 0;
                float value;
                memcpy(&value, &bits, sizeof(value));
                return float(min(double(maxradiance), value*scale));
            }

            bool loadhdr(const char *name, int &width, int &height, std::vector<vec> &pixels)
            {
                std::unique_ptr<stream> file(openfile(name, "rb"));
                string line;
                double scale;
                if(!file || !file->getline(line, sizeof(line)) || strncmp(line, "PF", 2) || !isspace(line[2]) ||
                   !file->getline(line, sizeof(line)) || sscanf(line, "%d %d", &width, &height) != 2 ||
                   width < 1 || height < 1 || width > 4096 || height > 4096 ||
                   !file->getline(line, sizeof(line)) || sscanf(line, "%lf", &scale) != 1 || !(fabs(scale) >= 1e-30 && fabs(scale) <= 1e30))
                    return false;
                pixels.resize(size_t(width)*height);
                std::vector<uint32_t> row(3*width);
                for(int y = height - 1; y >= 0; --y)
                {
                    if(file->get(row.data(), row.size()) != row.size()) return false;
                    if(scale < 0) lilswap(row.data(), row.size());
                    else bigswap(row.data(), row.size());
                    loopi(width)
                    {
                        vec &pixel = pixels[size_t(y)*width + i];
                        loopk(3) pixel[k] = hdrvalue(row[3*i + k], fabs(scale));
                    }
                }
                return true;
            }

            // GL cube order, with each source face mapped exactly as in drawenvbox.
            vec2 sourceuv(int face, float s, float t)
            {
                switch(face)
                {
                    case 0: return vec2(t, s);
                    case 1: return vec2(1 - t, 1 - s);
                    case 2: return vec2(s, 1 - t);
                    case 3: return vec2(1 - s, t);
                    default: return vec2(t, s);
                }
            }

            vec cubedirection(int face, float s, float t)
            {
                switch(face)
                {
                    case 0: return vec(1, -t, -s);
                    case 1: return vec(-1, -t, s);
                    case 2: return vec(s, 1, t);
                    case 3: return vec(s, -1, -t);
                    case 4: return vec(s, -t, 1);
                    default: return vec(-s, -t, -1);
                }
            }

            double cubearea(double s, double t)
            {
                return atan2(s*t, sqrt(1 + s*s + t*t));
            }

            template<class Fetch> void resampleface(int face, int w, int h, const Fetch &fetch)
            {
                loopj(radiancesize) loopi(radiancesize)
                {
                    const vec2 a = sourceuv(face, float(i)/radiancesize, float(j)/radiancesize);
                    const vec2 b = sourceuv(face, float(i + 1)/radiancesize, float(j + 1)/radiancesize);
                    const float x0 = min(a.x, b.x)*w, x1 = max(a.x, b.x)*w;
                    const float y0 = min(a.y, b.y)*h, y1 = max(a.y, b.y)*h;
                    vec sum(0);
                    float total = 0;
                    for(int y = int(y0); y < min(h, int(ceilf(y1))); ++y)
                        for(int x = int(x0); x < min(w, int(ceilf(x1))); ++x)
                        {
                            const float s = (2*x + 1.0f)/w - 1, t = (2*y + 1.0f)/h - 1;
                            const float r2 = 1 + s*s + t*t;
                            const float weight = (min(x1, x + 1.0f) - max(x0, float(x)))*
                                                 (min(y1, y + 1.0f) - max(y0, float(y)))/(r2*sqrtf(r2));
                            total += weight;
                            if(sky.solarcos < 1)
                            {
                                // Mask solar texels before filtering. The source UV transform is its own inverse.
                                const vec2 st = sourceuv(face, 0.5f*(s + 1), 0.5f*(t + 1));
                                if(cubedirection(face, 2*st.x - 1, 2*st.y - 1).normalize().dot(sky.solar) >= sky.solarcos) continue;
                            }
                            sum.add(vec(fetch(x, y)).mul(weight));
                        }
                    sky.radiance[(face*radiancesize + j)*radiancesize + i] = sum.div(total);
                }
            }

            bool loadfaces(Texture *const *faces)
            {
                constexpr int sourcefaces[] = { 1, 0, 2, 3, 5, 4 };
                sky.explicitHDR = false;
                sky.radiance.assign(6*radiancesize*radiancesize, vec(0));
                if(sky.hdr[0])
                {
                    bool complete = true;
                    std::vector<vec> pixels;
                    loopi(6)
                    {
                        defformatstring(facefile, "%s_%s.pfm", sky.hdr, cubemapsides[sourcefaces[i]].name);
                        string name;
                        copystring(name, makerelpath("packages/sky", facefile));
                        int w, h;
                        if(!loadhdr(name, w, h, pixels))
                        {
                            conoutf(CON_WARN, "Physical sky could not read %s; using the visible skybox faces.", name);
                            complete = false;
                            break;
                        }
                        resampleface(i, w, h, [&](int x, int y) { return pixels[size_t(y)*w + x]; });
                    }
                    if(complete)
                    {
                        sky.explicitHDR = true;
                        return true;
                    }
                    sky.radiance.assign(sky.radiance.size(), vec(0));
                }

                float decode[256];
                loopi(256) decode[i] = linear(i/255.0f);
                bool loaded = false;
                loopi(6)
                {
                    const Texture *face = faces[sourcefaces[i]];
                    if(!face || face == notexture) continue;
                    ImageData image;
                    if(!loadtexturedata(face->name, image, false) || !image.data || image.compressed || !image.bpp) continue;
                    resampleface(i, image.w, image.h, [&](int x, int y)
                    {
                        const uchar *p = image.data + size_t(y)*image.pitch + x*image.bpp;
                        return image.bpp < 3 ? vec(decode[p[0]]) : vec(decode[p[0]], decode[p[1]], decode[p[2]]);
                    });
                    loaded = true;
                }
                if(!loaded) sky.radiance.clear();
                return loaded;
            }

            void uploadfaces(Texture *const *faces)
            {
                sky.radiancepeak = vec(0);
                if(!loadfaces(faces)) return;
                for(const vec &pixel : sky.radiance) sky.radiancepeak.max(pixel);

                GLint previous;
                glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &previous);
                if(!sky.texture) glGenTextures(1, &sky.texture);
                glBindTexture(GL_TEXTURE_CUBE_MAP, sky.texture);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
                loopi(6) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGB32F, radiancesize, radiancesize, 0,
                                     GL_RGB, GL_FLOAT, sky.radiance.data() + i*radiancesize*radiancesize);
                glBindTexture(GL_TEXTURE_CUBE_MAP, previous);
            }

            vec lookupface(int face, float u, float v)
            {
                const float x = u*radiancesize - 0.5f, y = v*radiancesize - 0.5f;
                const int ix = int(floorf(x)), iy = int(floorf(y));
                const vec *base = sky.radiance.data() + face*radiancesize*radiancesize;
                const int x0 = clamp(ix, 0, radiancesize - 1), x1 = clamp(ix + 1, 0, radiancesize - 1);
                const int y0 = clamp(iy, 0, radiancesize - 1)*radiancesize, y1 = clamp(iy + 1, 0, radiancesize - 1)*radiancesize;
                const vec a = vec().lerp(base[y0 + x0], base[y0 + x1], x - ix);
                const vec b = vec().lerp(base[y1 + x0], base[y1 + x1], x - ix);
                return vec().lerp(a, b, y - iy);
            }

            void builddistribution(int res)
            {
                const int count = 6*res*res;
                std::vector<double> weights(count);
                std::vector<double> areas(res*res);
                std::vector<double> remaining(count);
                std::vector<int> small, large;
                small.reserve(count);
                large.reserve(count);
                sky.aliases.resize(count);
                double total = 0, totalarea = 0;
                const double step = 2.0/res;
                loopj(res) loopi(res)
                {
                    const double s = i*step - 1, t = j*step - 1;
                    const double area = cubearea(s + step, t + step) - cubearea(s, t + step) - cubearea(s + step, t) + cubearea(s, t);
                    areas[j*res + i] = area;
                    totalarea += 6*area;
                }
                const int taps = max(2, radiancesize/res);
                loopk(6) loopj(res) loopi(res)
                {
                    const int index = (k*res + j)*res + i;
                    double luminance = 0;
                    if(!sky.constant) for(int b = 0; b < taps; ++b) for(int a = 0; a < taps; ++a)
                    {
                        const float u = (i + (a + 0.5f)/taps)/res, v = (j + (b + 0.5f)/taps)/res;
                        if(sky.solarcos < 1 && cubedirection(k, 2*u - 1, 2*v - 1).normalize().dot(sky.solar) >= sky.solarcos)
                            continue;
                        const vec L = lookupface(k, u, v).mul(sky.chroma);
                        luminance += L.x*0.2126 + L.y*0.7152 + L.z*0.0722;
                    }
                    weights[index] = luminance*areas[j*res + i]/(taps*taps);
                    total += weights[index];
                }
                loopi(count)
                {
                    const double uniform = areas[i%(res*res)]/totalarea;
                    const double probability = total > 0 ? (1 - uniformfraction)*weights[i]/total + uniformfraction*uniform : uniform;
                    remaining[i] = probability*count;
                    sky.aliases[i] = { 1, uint32_t(i), float(probability) };
                    (remaining[i] < 1 ? small : large).push_back(i);
                }
                while(!small.empty() && !large.empty())
                {
                    const int low = small.back(), high = large.back();
                    small.pop_back();
                    large.pop_back();
                    sky.aliases[low].threshold = float(remaining[low]);
                    sky.aliases[low].alternate = uint32_t(high);
                    remaining[high] += remaining[low] - 1;
                    (remaining[high] < 1 ? small : large).push_back(high);
                }
                sky.resolution = res;
                ++sky.updates;
            }

            void uploaddistribution()
            {
                GLint previous;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
                if(!sky.distribution) glGenBuffers_(1, &sky.distribution);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, sky.distribution);
                const uint32_t counters[countercount] = {};
                const size_t bytes = sky.aliases.size()*sizeof(Alias);
                if(sky.capacity < sizeof(counters) + bytes)
                {
                    sky.capacity = sizeof(counters) + bytes;
                    glBufferData_(GL_SHADER_STORAGE_BUFFER, sky.capacity, NULL, GL_DYNAMIC_DRAW);
                }
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, sizeof(counters), counters);
                if(bytes) glBufferSubData_(GL_SHADER_STORAGE_BUFFER, sizeof(counters), bytes, sky.aliases.data());
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, previous);
            }

            void recordcpu(profiling::Pass pass, Uint64 start)
            {
                if(start) profiling::record(profiling::track(pass), pass,
                                            1000.0*(SDL_GetPerformanceCounter() - start)/SDL_GetPerformanceFrequency());
            }
        }

        void cleanupsky()
        {
            if(sky.texture) glDeleteTextures(1, &sky.texture);
            if(sky.distribution) glDeleteBuffers_(1, &sky.distribution);
            sky = Sky();
        }

        bool updatesky(bool sunactive, GPULight &light)
        {
            sky.enabled = false;
            const bool realtime = lightingsky && lightingskyintensity > 0 && !(editmode && fullbright);
            const bool bake = baking::lightmapbakewatching(baking::SKY_BAKE) || baking::lightmapbakewatching(baking::INDIRECT_BAKE);
            if(!realtime && !bake)
            {
                sky.available = false;
                return false;
            }
            const bool tintchanged = sky.tintbytes != skyboxcolour;
            if(tintchanged)
            {
                invalidatelightinghistory(TEMPORAL_SKY);
                sky.tintbytes = skyboxcolour;
                sky.tint = vec(linear(skyboxcolour.x/255.0f), linear(skyboxcolour.y/255.0f), linear(skyboxcolour.z/255.0f));
            }
            const float peak = max(sky.tint.x, max(sky.tint.y, sky.tint.z));
            sky.intensity = lightingskyintensity;

            Texture *const *faces = getskyboxfaces();
            bool sourcechanged = !sky.sourcechecked || strcmp(sky.hdr, lightingskyhdr);
            loopi(6)
            {
                const GLuint id = faces[i] && faces[i] != notexture ? faces[i]->id : 0;
                sourcechanged |= id != sky.faces[i];
                sky.faces[i] = id;
            }
            const bool separatesun = sunactive && lightingskysolradius > 0;
            const float yaw = lightingskysolyaw*RAD, pitch = lightingskysolpitch*RAD;
            const vec solar = separatesun ? vec(cosf(yaw)*cosf(pitch), sinf(yaw)*cosf(pitch), sinf(pitch)).normalize() : vec(0);
            const float cosine = separatesun ? cosf(lightingskysolradius*RAD) : 1;
            const vec chroma = peak > 0 ? vec(sky.tint).div(peak) : vec(0);
            sourcechanged |= sky.solar != solar || sky.solarcos != cosine;
            sky.solar = solar;
            sky.solarcos = cosine;
            const Uint64 syncstart = profiling::recordingframe ? SDL_GetPerformanceCounter() : 0;
            if(sourcechanged)
            {
                sky.sourcechecked = true;
                copystring(sky.hdr, lightingskyhdr);
                uploadfaces(faces);
            }

            // An authored HDR environment is complete. Otherwise follow the visible skybox/atmosphere selection.
            const bool atmosphere = !lightingskyconstant && !sky.explicitHDR && hasatmospherelighting();
            const bool directionalchange = sourcechanged || sky.chroma != chroma || sky.constant != lightingskyconstant ||
                                           (sky.atmosphere != 0) != atmosphere;
            if(lightingtemporalvalidation)
            {
                const uint revision = atmosphere ? atmospherelightingrevision() : 0;
                if(revision != sky.atmosphererevision) invalidatelightinghistory(TEMPORAL_SKY);
                sky.atmosphererevision = revision;
                const float rotation = getskyboxrotation();
                const vec direction = atmosphere ? getdirectionallightdir() : vec(0);
                float angularchange = peak > 0 && !lightingskyconstant && !vec(sky.radiancepeak).iszero() ?
                                      fabsf(remainderf(rotation - sky.temporalrotation, 2.0f*PI)) : 0;
                if(atmosphere)
                {
                    // Chord length is well conditioned for small frame-to-frame rotations.
                    const float chord = direction.dist(sky.atmospheredirection);
                    angularchange = max(angularchange, 2.0f*asinf(min(1.0f, chord*0.5f)));
                }
                // Allow samples spanning about one degree under continuous rotation.
                sky.temporalframes = clamp(RAD/max(angularchange, 1e-8f), 1.0f, 255.0f);
                sky.temporalrotation = rotation;
                sky.atmospheredirection = direction;
            }
            sky.atmosphere = atmosphere ? prepareatmospherelighting() : 0;
            sky.constant = lightingskyconstant;
            if(directionalchange)
            {
                invalidatelightinghistory(TEMPORAL_SKY);
                ++sky.revision;
                sky.chroma = chroma;
                sky.resolution = 0;
                sky.aliases.clear();
            }
            else if(tintchanged) ++sky.revision;
            sky.backdrop = !vec(sky.radiancepeak).mul(sky.tint).iszero();
            sky.available = sky.constant > 0 || sky.atmosphere || sky.backdrop;
            sky.enabled = realtime && sky.available;
            // Procedural scattering has no CPU alias table. Use a hemisphere PDF with full support.
            const bool build = sky.available && !sky.atmosphere &&
                               ((realtime && lightingskydebug && !probes::active() && lightingskyimportance == 1) ||
                                (!sky.constant && gi::environmentimportance())) &&
                               sky.resolution != lightingskydistributionres;
            if(build)
            {
                const Uint64 start = profiling::recordingframe ? SDL_GetPerformanceCounter() : 0;
                builddistribution(lightingskydistributionres);
                recordcpu(profiling::SKY_DISTRIBUTION_CPU, start);
                uploaddistribution();
            }
            if(sky.available && !sky.distribution) uploaddistribution();
            if(directionalchange || build) recordcpu(profiling::SKY_RESOURCES_CPU, syncstart);
            if(!realtime || (!sky.enabled && sky.radiance.empty())) return false;
            light = makelight(SKY_LIGHT_ID, SKY, VISIBLE | SHADOW | DYNAMIC_SHADOW | (sky.enabled ? uint32_t(ENABLED) : 0u),
                              sky.tint, sky.intensity);
            light.metadata[3] = sky.revision;
            return true;
        }

        float temporalskyframes()
        {
            return sky.temporalframes;
        }

        unsigned int temporalskyoccluders()
        {
            if(!lightingskyvisibility) return 0;
            const uint statics = raytracing::WORLD | raytracing::STATIC_MODEL;
            const uint dynamics = raytracing::DYNAMIC | raytracing::CHARACTER | raytracing::RAGDOLL | raytracing::BOUNCER;
            return (lightingskymask & 1 ? statics : 0) | (lightingskymask & 2 ? dynamics : 0);
        }

        unsigned int skytexture()
        {
            return sky.radiance.empty() ? 0 : sky.texture;
        }

        bool physicalskysourceactive()
        {
            return sky.enabled && !probes::active();
        }

        bool bakeskyactive()
        {
            return sky.available;
        }

        float gibakeskyintensity()
        {
            return lightingsky && sky.available ? sky.intensity : 0.0f;
        }

        unsigned int skyatmosphererevision()
        {
            return sky.atmosphere ? atmospherelightingrevision() : 0;
        }

        unsigned int skysourcerevision()
        {
            return sky.revision;
        }

        bool skydebugvisibilityrequested()
        {
            return !probes::active() && lightingsky && lightingskyvisibility && lightingskyintensity > 0 && !(editmode && fullbright);
        }

        bool skytracedebug()
        {
            return lightingskydebug == 8 || lightingskydebug == 9 || lightingskydebug >= 11;
        }

        Shader *loadskydebugshader(const DirectLayout &layout)
        {
            defformatstring(name, "physicallighting_skydebug_%d_%d_%d_%d", layout.mode, layout.depthformat, int(layout.packednormal),
                            int(layout.bluenoise));
            Shader *shader = generateshader(name, "physicallightshader %s %d %d 0 0 0 0 0 0 0 1 0 %d", name, layout.mode,
                                            int(layout.packednormal), int(layout.bluenoise));
            return shader != nullshader ? shader : nullptr;
        }

        SkyBindings::SkyBindings(bool enabled, int textureunit, bool diagnostics)
            : unit(enabled ? textureunit : -1)
        {
            if(unit < 0) return;
            glActiveTexture_(GL_TEXTURE0 + unit);
            glGetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &texture);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, unit, &sampler);
            glBindSampler_(unit, 0);
            glBindTexture(GL_TEXTURE_CUBE_MAP, sky.texture);
            if(sky.atmosphere)
            {
                glActiveTexture_(GL_TEXTURE0 + unit + 2);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &atmospheretexture);
                glGetIntegeri_v_(GL_SAMPLER_BINDING, unit + 2, &atmospheresampler);
                glBindSampler_(unit + 2, 0);
                glBindTexture(GL_TEXTURE_2D, sky.atmosphere);
            }
            glActiveTexture_(GL_TEXTURE0);
            seamless = glIsEnabled(GL_TEXTURE_CUBE_MAP_SEAMLESS) != GL_FALSE;
            if(!seamless) glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
            glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, skybinding, &buffer);
            if(buffer)
            {
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, skybinding, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, skybinding, &size);
            }
            if(diagnostics && lightingskydebug == 11)
            {
                const uint32_t zero[countercount] = {};
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, sky.distribution);
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, sizeof(zero), zero);
            }
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, skybinding, sky.distribution);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
        }

        SkyBindings::~SkyBindings()
        {
            if(unit < 0) return;
            glActiveTexture_(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_CUBE_MAP, texture);
            glBindSampler_(unit, sampler);
            if(sky.atmosphere)
            {
                glActiveTexture_(GL_TEXTURE0 + unit + 2);
                glBindTexture(GL_TEXTURE_2D, atmospheretexture);
                glBindSampler_(unit + 2, atmospheresampler);
            }
            glActiveTexture_(GL_TEXTURE0);
            if(!seamless) glDisable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
            if(size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, skybinding, buffer, GLintptr(offset), GLsizeiptr(size));
            else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, skybinding, buffer);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
        }

        void SkyBindings::bind(bool giimportance, bool bake, bool bakeintensity) const
        {
            const int sampler = giimportance ? (sky.constant ? 0 : sky.resolution) :
                                lightingskyimportance == 0 ? 0 : lightingskyimportance == 2 || sky.atmosphere ? -1 : sky.resolution;
            LOCALPARAMI(physicalSkySettings, unit < 0 ? 0 : bake ? 1 : lightingskysamples, sampler, bake ? 0 : lightingskydebug,
                        lightingskyvisibility ? lightingskymask : 0);
            if(unit < 0) return;
            const float rotation = bake ? baking::lightmapbakerotation() : getskyboxrotation();
            LOCALPARAMF(physicalSkyRotation, cosf(rotation), sinf(rotation));
            LOCALPARAMF(physicalSkyEmission, sky.tint.x, sky.tint.y, sky.tint.z, bake && !bakeintensity ? 1.0f : sky.intensity);
            LOCALPARAMF(physicalSkySolar, sky.solar.x, sky.solar.y, sky.solar.z, sky.solarcos);
            LOCALPARAMF(physicalSkySource, sky.constant, float(sky.atmosphere != 0), float(sky.backdrop));
            if(sky.atmosphere) bindatmospherelighting();
        }

        ICOMMAND(lightingskyreport, "", (),
        {
            conoutf("Physical sky: revision %u, %u distributions, %d per face, %u alias bytes, %u radiance bytes",
                    sky.revision, sky.updates, sky.resolution, uint(sky.capacity), skytexture() ? 6*radiancesize*radiancesize*12 : 0);
            conoutf("Physical sky source: %s", !sky.enabled ? "disabled or empty" : sky.constant ? "constant" :
                    sky.explicitHDR ? "linear HDR cubemap" :
                    sky.atmosphere ? (sky.backdrop ? "atmosphere + LDR cubemap" : "atmosphere") :
                    sky.backdrop ? "sRGB-decoded LDR cubemap" : "none");
            if(lightingskydebug != 11 || !sky.enabled || !sky.distribution) return;
            GLint previous;
            uint32_t counts[countercount] = {};
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glBindBuffer_(GL_COPY_READ_BUFFER, sky.distribution);
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(counts), counts);
            glBindBuffer_(GL_COPY_READ_BUFFER, previous);
            conoutf("Physical sky: %u samples, %u rejected, %u radiance texture fetches", counts[0], counts[1], counts[2]);
            const double rays = max(1u, counts[3]);
            conoutf("Physical sky: %u AnyHit, %u occluded, %u visible, %.2f nodes/ray, %.2f triangles/ray",
                    counts[3], counts[4], counts[5], counts[6]/rays, counts[7]/rays);
        });

        ICOMMAND(lightingskyreload, "", (), { sky.sourcechecked = false; });
    }
}
