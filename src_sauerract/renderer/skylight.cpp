#include "engine.h"
#include "lighting/lights.h"
#include "lighting/lighting.h"
#include "profiler.h"
#include "skylight.h"

extern int atmo;
extern float atmobright, atmohaze, atmodensity, atmoozone, atmoalpha, atmosunlightscale;
extern bvec atmosunlight, skyboxcolour;

namespace renderer
{
    namespace skylight
    {
        static int visibilitywidth = -1, visibilityheight = -1, visibilitydepth = -1, visibilityworldsize = -1;
        static GLuint visibilitytexture = 0;
        static vector<uchar> visibilitypixels;
        static bool visibilitydirty = false;
        static ivec visibilitydirtymin(0, 0, 0), visibilitydirtymax(0, 0, 0);

        static void reset();

        namespace
        {
            CVAR1R(skylight, 0);
            FVARR(skylightscale, 0, 1, 16);
            FVARR(giaoscale, 0, 3, 1e3f);
            FVARR(skycubelight, 0, 1.75f, 4.0f);
            FVARR(skycubelightmin, 0, 0.05f, 1.0f);
            VARFP(skycubeocclusion, 0, 1, 1, reset());
            VARFP(skycubeocclreduce, 0, 4, 6, reset());
            FVARFP(skycubeoccloffset, 0, 2.0f, 64.0f, reset());
            FVARFP(skycubeocclmaxdist, 1, 65536.0f, 1e7f, reset());
            FVARFP(skycubeocclsoft, 0, 256.0f, 1e6f, reset());
            VARP(skycubeocclrate, 1, 1, 8);
            VARP(skycubeocclbatch, 1, 8, 1024);
            FVARP(skycubeocclblend, 0, 0.35f, 1.0f);
            ICOMMAND(rebuildskylightmap, "", (), { reset(); setup(); });
        }

        static bool cubetintsvalid = false;
        static int texids[6] = { 0, 0, 0, 0, 0, 0 };
        static int texw[6] = { 0, 0, 0, 0, 0, 0 };
        static int texh[6] = { 0, 0, 0, 0, 0, 0 };
        static bvec tintcolour(0, 0, 0);
        static vec cubetint[6] =
        {
            vec(1, 1, 1), vec(1, 1, 1), vec(1, 1, 1),
            vec(1, 1, 1), vec(1, 1, 1), vec(1, 1, 1)
        };
        static vec2 cubefront(0, -1);

        static inline vec fetchrgba(const ImageData &img, int x, int y)
        {
            x = clamp(x, 0, img.w-1);
            y = clamp(y, 0, img.h-1);
            int pitch = img.pitch ? img.pitch : img.w * img.bpp;
            const uchar *p = img.data ? img.data + y * pitch + x * img.bpp : NULL;
            if(!p) return vec(1, 1, 1);
            switch(img.bpp)
            {
                case 1:
                case 2:
                {
                    float g = p[0] / 255.0f;
                    return vec(g, g, g);
                }
                case 3:
                default:
                    return vec(p[0]/255.0f, p[1]/255.0f, p[2]/255.0f);
                case 4:
                    return vec(p[0]/255.0f, p[1]/255.0f, p[2]/255.0f);
            }
        }

        static vec sampleface(const ImageData &img, float s, float t)
        {
            if(!img.data || img.w <= 0 || img.h <= 0 || img.compressed) return vec(1, 1, 1);
            s = clamp(s, 0.0f, 1.0f);
            t = clamp(t, 0.0f, 1.0f);
            float x = s * max(img.w - 1, 0), y = t * max(img.h - 1, 0);
            int x0 = int(floorf(x)), y0 = int(floorf(y));
            int x1 = min(x0 + 1, img.w - 1), y1 = min(y0 + 1, img.h - 1);
            float fx = x - x0, fy = y - y0;
            vec c00 = fetchrgba(img, x0, y0),
                c10 = fetchrgba(img, x1, y0),
                c01 = fetchrgba(img, x0, y1),
                c11 = fetchrgba(img, x1, y1);
            vec c0 = vec(c00).mul(1.0f - fx).add(vec(c10).mul(fx));
            vec c1 = vec(c01).mul(1.0f - fx).add(vec(c11).mul(fx));
            return c0.mul(1.0f - fy).add(c1.mul(fy));
        }

        static vec lightingtint(vec c)
        {
            c.x = max(c.x, 0.0f);
            c.y = max(c.y, 0.0f);
            c.z = max(c.z, 0.0f);

            float peak = max(c.x, max(c.y, c.z));
            if(peak > 0.72f)
            {
                float softpeak = 0.72f + (peak - 0.72f) * 0.30f;
                c.mul(softpeak / max(peak, 1e-4f));
            }

            float lum = c.x*0.2126f + c.y*0.7152f + c.z*0.0722f;
            const float keepsat = 0.88f;
            c.x = lum + (c.x - lum) * keepsat;
            c.y = lum + (c.y - lum) * keepsat;
            c.z = lum + (c.z - lum) * keepsat;
            return c;
        }

        static inline vec lerpvec(const vec &a, const vec &b, float t)
        {
            t = clamp(t, 0.0f, 1.0f);
            return vec(a).mul(1.0f - t).add(vec(b).mul(t));
        }

        static inline float smoothstepf(float e0, float e1, float x)
        {
            float t = e0 != e1 ? clamp((x - e0) / (e1 - e0), 0.0f, 1.0f) : (x >= e1 ? 1.0f : 0.0f);
            return t*t*(3.0f - 2.0f*t);
        }

        static void accumfaceavg(vec &sum, float &weight, const ImageData &img, float s, float t, float sw)
        {
            if(sw <= 0 || !img.data || img.compressed) return;
            sum.add(sampleface(img, s, t).mul(sw));
            weight += sw;
        }

        static vec averageface(const ImageData &img)
        {
            vec sum(0, 0, 0);
            float weight = 0.0f;
            static const struct tap { float s, t, w; } taps[] =
            {
                { 0.50f, 0.50f, 2.2f },
                { 0.22f, 0.22f, 0.9f }, { 0.50f, 0.22f, 1.0f }, { 0.78f, 0.22f, 0.9f },
                { 0.22f, 0.50f, 1.0f },                             { 0.78f, 0.50f, 1.0f },
                { 0.22f, 0.78f, 0.9f }, { 0.50f, 0.78f, 1.0f }, { 0.78f, 0.78f, 0.9f }
            };
            for(int i = 0; i < int(sizeof(taps)/sizeof(taps[0])); ++i)
                accumfaceavg(sum, weight, img, taps[i].s, taps[i].t, taps[i].w);
            return weight > 0 ? sum.mul(1.0f / weight) : vec(1, 1, 1);
        }

        static vec proceduraldircolor(const vec &dir)
        {
            vec fog = fogcolour.tocolor();
            vec suncol = !atmosunlight.iszero() ? atmosunlight.tocolor().mul(atmosunlightscale)
                                                : getdirectionallightcolor().tocolor().mul(getdirectionallightscale());
            if(suncol.x + suncol.y + suncol.z <= 1e-4f) suncol = vec(1, 1, 1);

            float sunup = clamp(getdirectionallightdir().z * 0.5f + 0.5f, 0.0f, 1.0f);
            float sunset = 1.0f - smoothstepf(0.35f, 0.85f, sunup);
            float haze = clamp(atmohaze * 0.20f, 0.0f, 1.0f);
            float density = clamp(1.0f - exp2f(-0.35f*max(atmodensity, 0.0f)), 0.0f, 1.0f);
            float ozone = clamp(atmoozone, 0.0f, 1.0f);
            float atmosmix = clamp(0.35f + 0.65f*atmoalpha, 0.0f, 1.0f);
            float brightscale = clamp(atmobright, 0.0f, 8.0f);
            float customsun = !atmosunlight.iszero() ? 1.0f : 0.0f;

            vec2 sunh(getdirectionallightdir());
            if(sunh.squaredlen() > 1e-6f) sunh.normalize();
            else sunh = vec2(0, -1);

            float z = clamp(dir.z, -1.0f, 1.0f);
            float upk = smoothstepf(-0.05f, 0.85f, z);
            float downk = smoothstepf(-0.05f, 0.95f, -z);
            float horiz = 1.0f - fabsf(z);
            horiz = smoothstepf(0.0f, 1.0f, horiz);

            float sunalign = clamp(vec2(dir).dot(sunh), -1.0f, 1.0f);
            float sunglow = powf(max(sunalign, 0.0f), 4.0f) * (0.15f + 0.85f*horiz) * (0.15f + 0.85f*sunset);
            float backcool = powf(max(-sunalign, 0.0f), 2.0f) * horiz * (0.10f + 0.20f*haze);

            vec rayleigh(0.46f, 0.62f, 1.00f);
            vec zenbase = lerpvec(rayleigh, fog, 0.35f + 0.35f*haze);
            vec horbase = lerpvec(fog, lerpvec(rayleigh, fog, 0.65f), 0.35f);
            vec gndbase = lerpvec(lerpvec(fog, horbase, 0.35f), vec(0.18f, 0.18f, 0.20f), 0.35f);
            vec warm = lerpvec(vec(1.00f, 0.58f, 0.38f), suncol, 0.65f);
            vec cool = lerpvec(rayleigh, fog, 0.60f + 0.15f*ozone);

            vec c = lerpvec(horbase, zenbase, upk);
            c = lerpvec(c, gndbase, downk * (0.55f + 0.45f*density));
            c = lerpvec(c, warm, sunglow);
            c = lerpvec(c, cool, backcool);
            c = lerpvec(c, vec(c).mul(1.0f - 0.14f*ozone), 0.40f * upk);

            // Density should noticeably alter the final ambient tint.
            c = lerpvec(c, fog, 0.25f*density*(0.30f + 0.70f*horiz));
            c.mul(1.0f - 0.30f*density*(0.25f + 0.75f*(1.0f - upk)));

            // Keep atmospheric tint influence visible even when the sky is partially transparent.
            c = lerpvec(vec(1, 1, 1), c, atmosmix);

            // Ozone pushes toward cooler/blue skylight for ambient response.
            vec ozonepush = lerpvec(vec(1, 1, 1), vec(0.88f, 0.96f, 1.18f), 0.75f*ozone);
            c.mul(ozonepush);

            // Let custom atmosunlight tint influence all faces, not only forward-scattering zones.
            vec sunhint = lightingtint(vec(suncol).mul(0.80f).add(vec(0.20f, 0.20f, 0.20f)));
            c = lerpvec(c, vec(c).mul(sunhint), customsun ? 0.70f : (0.20f + 0.25f*sunset));

            c = lightingtint(c);
            c.mul(0.35f + 0.65f*brightscale);
            c.max(0.0f);
            return c;
        }

        static vec sampleproceduralface(const vec &normal, const vec &tangent, const vec &bitangent)
        {
            static const struct tap { float u, v, w; } taps[] =
            {
                { 0.50f, 0.50f, 2.2f },
                { 0.22f, 0.22f, 0.9f }, { 0.50f, 0.22f, 1.0f }, { 0.78f, 0.22f, 0.9f },
                { 0.22f, 0.50f, 1.0f },                             { 0.78f, 0.50f, 1.0f },
                { 0.22f, 0.78f, 0.9f }, { 0.50f, 0.78f, 1.0f }, { 0.78f, 0.78f, 0.9f }
            };
            vec sum(0, 0, 0);
            float weight = 0.0f;
            loopi(int(sizeof(taps)/sizeof(taps[0])))
            {
                float u = (taps[i].u - 0.5f)*1.35f, v = (taps[i].v - 0.5f)*1.35f;
                vec dir = vec(normal).add(vec(tangent).mul(u)).add(vec(bitangent).mul(v));
                if(dir.squaredlen() > 1e-6f) dir.normalize();
                else dir = normal;
                sum.add(proceduraldircolor(dir).mul(taps[i].w));
                weight += taps[i].w;
            }
            return weight > 0.0f ? sum.mul(1.0f/weight) : proceduraldircolor(normal);
        }

        static void proceduralcubetints(vec out[6], vec2 &front)
        {
            front = vec2(getdirectionallightdir());
            if(front.squaredlen() > 1e-6f) front.normalize();
            else front = vec2(0, -1);
            vec2 right(-front.y, front.x);
            vec frontv(front.x, front.y, 0.0f),
                rightv(right.x, right.y, 0.0f),
                upv(0.0f, 0.0f, 1.0f);

            out[0] = sampleproceduralface(vec(-rightv.x, -rightv.y, 0.0f), frontv, upv); // lf
            out[1] = sampleproceduralface(vec( rightv.x,  rightv.y, 0.0f), vec(frontv).neg(), upv); // rt
            out[2] = sampleproceduralface(vec(-frontv.x, -frontv.y, 0.0f), vec(rightv).neg(), upv); // bk
            out[3] = sampleproceduralface(vec( frontv.x,  frontv.y, 0.0f), rightv, upv); // ft
            out[4] = sampleproceduralface(vec(0.0f, 0.0f, -1.0f), rightv, vec(frontv).neg()); // dn
            out[5] = sampleproceduralface(vec(0.0f, 0.0f,  1.0f), rightv, frontv); // up
        }

        static bool cubetintsneedupdate(Texture *const *sky, bool havefaces)
        {
            if(!cubetintsvalid) return true;
            if(tintcolour != skyboxcolour) return true;
            if(!havefaces && atmo) return true; // atmospheric fallback can change with sun/atmo params
            loopi(6)
            {
                Texture *t = sky[i];
                int id = t && t != notexture ? t->id : 0;
                int w = t && t != notexture ? t->w : 0;
                int h = t && t != notexture ? t->h : 0;
                if(texids[i] != id || texw[i] != w || texh[i] != h) return true;
            }
            return false;
        }

        static void buildcubetints(Texture *const *sky)
        {
            cubetintsvalid = true;
            tintcolour = skyboxcolour;
            loopi(6)
            {
                Texture *t = sky[i];
                texids[i] = t && t != notexture ? t->id : 0;
                texw[i] = t && t != notexture ? t->w : 0;
                texh[i] = t && t != notexture ? t->h : 0;
            }

            loopi(6) cubetint[i] = vec(1, 1, 1);
            cubefront = vec2(0, -1);

            ImageData faceimg[6];
            bool faceloaded[6] = { false, false, false, false, false, false };
            bool anyloaded = false;
            loopi(6) if(sky[i] && sky[i] != notexture && sky[i]->name && sky[i]->w > 0 && sky[i]->h > 0)
            {
                // Texture names can contain inline commands (for example
                // <nocompress>). Use the texture-data path so those commands are
                // parsed instead of being mistaken for part of the file name.
                faceloaded[i] = loadtexturedata(sky[i]->name, faceimg[i], false) && faceimg[i].data && !faceimg[i].compressed;
                anyloaded = anyloaded || faceloaded[i];
            }

            vec skycol = skyboxcolour.tocolor();
            if(anyloaded)
            {
                loopi(6)
                {
                    cubetint[i] = skycol;
                    if(faceloaded[i]) cubetint[i] = lightingtint(averageface(faceimg[i])).mul(skycol);
                }
                cubefront = vec2(0, -1);
            }
            else if(atmo)
            {
                proceduralcubetints(cubetint, cubefront);
            }
            else
            {
                loopi(6) cubetint[i] = skycol;
                cubefront = vec2(0, -1);
            }

            loopi(6) if(faceimg[i].data) faceimg[i].cleanup();
        }

        void invalidatecubetints()
        {
            cubetintsvalid = false;
        }

        static void getcubetints(vec colors[6], vec2 &front)
        {
            Texture *const *sky = getskyboxfaces();
            bool havefaces = false;
            loopi(6) if(sky[i] && sky[i] != notexture) { havefaces = true; break; }

            if(cubetintsneedupdate(sky, havefaces)) buildcubetints(sky);
            loopi(6) colors[i] = cubetint[i];
            front = cubefront;
            if(havefaces || atmo)
            {
                float a = -getskyboxrotation();
                float ca = cosf(a), sa = sinf(a);
                front = vec2(front.x*ca - front.y*sa, front.x*sa + front.y*ca);
            }
        }

        static inline int visibilityresolution()
        {
            int mapsize = max(worldsize, 1);
            return clamp(max(mapsize >> skycubeocclreduce, 4), 4, 64);
        }

        void invalidate()
        {
            if(worldsize <= 0) return;
            visibilitydirty = true;
            visibilitydirtymin = ivec(0, 0, 0);
            visibilitydirtymax = ivec(worldsize, worldsize, worldsize);
        }

        void invalidate(const ivec &bbmin, const ivec &bbmax)
        {
            if(worldsize <= 0) return;
            ivec dirtymin = bbmin, dirtymax = bbmax;
            dirtymin.max(0);
            dirtymax.min(worldsize);
            if(dirtymin.x >= dirtymax.x || dirtymin.y >= dirtymax.y || dirtymin.z >= dirtymax.z) return;
            if(!visibilitydirty)
            {
                visibilitydirty = true;
                visibilitydirtymin = dirtymin;
                visibilitydirtymax = dirtymax;
            }
            else
            {
                visibilitydirtymin.min(dirtymin);
                visibilitydirtymax.max(dirtymax);
            }
        }

        static inline uchar computesample(int x, int y, int z, float cell, float startoffset, float maxdist, float soft, const vec &up)
        {
            vec start((x + 0.5f)*cell, (y + 0.5f)*cell, (z + 0.5f)*cell);
            if(startoffset > 0.0f)
            {
                if(raycube(start, up, startoffset, RAY_CLIPMAT|RAY_POLY|RAY_SKIPFIRST) < startoffset) return 0;
                start.madd(up, startoffset);
            }
            float updist = raycube(start, up, maxdist, RAY_CLIPMAT|RAY_POLY|RAY_SKIPFIRST);
            float visibility = soft <= 1e-3f ? (updist >= maxdist ? 1.0f : 0.0f) : clamp((updist - (maxdist - soft))/soft, 0.0f, 1.0f);
            return uchar(clamp(int(visibility*255.0f + 0.5f), 0, 255));
        }

        static void build()
        {
            int resolution = visibilityresolution();
            if(resolution == visibilitywidth && resolution == visibilityheight && resolution == visibilitydepth && visibilitytexture &&
               visibilityworldsize == worldsize) return;

            visibilitywidth = visibilityheight = visibilitydepth = resolution;
            int total = visibilitywidth*visibilityheight*visibilitydepth;
            visibilitypixels.setsize(0);
            visibilitypixels.reserve(total);
            visibilitypixels.advance(total);

            if(!skycubeocclusion) memset(visibilitypixels.getbuf(), 255, total);
            else
            {
                float maxdist = max(skycubeocclmaxdist, 1.0f), startoffset = max(skycubeoccloffset, 0.0f), soft = max(skycubeocclsoft, 0.0f);
                vec up(0, 0, 1);
                float cell = float(max(worldsize, 1))/float(resolution);
                loop(z, visibilitydepth) loop(y, visibilityheight) loop(x, visibilitywidth)
                {
                    visibilitypixels[(z*visibilityheight + y)*visibilitywidth + x] = computesample(x, y, z, cell, startoffset, maxdist, soft, up);
                }
            }

            if(!visibilitytexture) glGenTextures(1, &visibilitytexture);
            create3dtexture(visibilitytexture, visibilitywidth, visibilityheight, visibilitydepth, visibilitypixels.getbuf(), 7, 1,
                            hasTRG ? GL_R8 : GL_LUMINANCE8);
            visibilityworldsize = worldsize;
            visibilitydirty = false;
        }

        static void update()
        {
            if(!visibilitydirty) return;
            visibilitydirty = false;
            if(!visibilitytexture || visibilitywidth <= 0 || visibilityheight <= 0 || visibilitydepth <= 0 || worldsize <= 0 ||
               visibilitypixels.empty() || !skycubeocclusion) return;

            float mapsize = float(max(worldsize, 1));
            float xscale = visibilitywidth/mapsize, yscale = visibilityheight/mapsize, zscale = visibilitydepth/mapsize;
            int x1 = clamp(int(floor(visibilitydirtymin.x*xscale)) - 1, 0, visibilitywidth - 1),
                y1 = clamp(int(floor(visibilitydirtymin.y*yscale)) - 1, 0, visibilityheight - 1), z1 = 0;
            int x2 = clamp(int(ceil(visibilitydirtymax.x*xscale)) + 1, 1, visibilitywidth),
                y2 = clamp(int(ceil(visibilitydirtymax.y*yscale)) + 1, 1, visibilityheight),
                z2 = clamp(int(ceil(visibilitydirtymax.z*zscale)) + 1, 1, visibilitydepth);
            if(x1 >= x2 || y1 >= y2 || z1 >= z2) return;

            float maxdist = max(skycubeocclmaxdist, 1.0f), startoffset = max(skycubeoccloffset, 0.0f), soft = max(skycubeocclsoft, 0.0f);
            float cell = mapsize/float(visibilitywidth);
            vec up(0, 0, 1);
            int width = x2 - x1, height = y2 - y1, depth = z2 - z1, total = width*height*depth;
            vector<uchar> subpixels;
            subpixels.reserve(total);
            subpixels.advance(total);
            int index = 0;
            for(int z = z1; z < z2; z++) for(int y = y1; y < y2; y++) for(int x = x1; x < x2; x++)
            {
                uchar visibility = computesample(x, y, z, cell, startoffset, maxdist, soft, up);
                visibilitypixels[(z*visibilityheight + y)*visibilitywidth + x] = visibility;
                subpixels[index++] = visibility;
            }

            if(glTexSubImage3D_)
            {
                GLint unpack = 4;
                glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack);
                if(unpack != 1) glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glBindTexture(GL_TEXTURE_3D, visibilitytexture);
                glTexSubImage3D_(GL_TEXTURE_3D, 0, x1, y1, z1, width, height, depth, hasTRG ? GL_RED : GL_LUMINANCE, GL_UNSIGNED_BYTE,
                                 subpixels.getbuf());
                if(unpack != 1) glPixelStorei(GL_UNPACK_ALIGNMENT, unpack);
            }
            else create3dtexture(visibilitytexture, visibilitywidth, visibilityheight, visibilitydepth, visibilitypixels.getbuf(), 7, 1,
                                 hasTRG ? GL_R8 : GL_LUMINANCE8);
        }

        void setup()
        {
            const int resolution = visibilityresolution();
            const bool rebuild = !visibilitytexture || visibilitywidth != resolution || visibilityheight != resolution ||
                                 visibilitydepth != resolution || visibilityworldsize != worldsize;
            if(!rebuild && !visibilitydirty) return;
            const Uint64 start = profiling::recordingframe ? SDL_GetPerformanceCounter() : 0;
            if(rebuild) build();
            else update();
            if(start)
                profiling::record(profiling::track(profiling::LEGACY_SKY_AO_CPU), profiling::LEGACY_SKY_AO_CPU,
                                  1000.0*(SDL_GetPerformanceCounter() - start)/SDL_GetPerformanceFrequency());
        }

        static void reset()
        {
            if(visibilitytexture) glDeleteTextures(1, &visibilitytexture);
            visibilitytexture = 0;
            visibilitywidth = visibilityheight = visibilitydepth = visibilityworldsize = -1;
            visibilitydirty = false;
            visibilitypixels.setsize(0);
        }

        void cleanup()
        {
            reset();
        }

        static void bindtexture(int unit)
        {
            glActiveTexture_(GL_TEXTURE0 + unit);
            // Physical opaque lighting never binds this texture. Build it on demand for remaining users.
            if(lighting::raytracedlighting || !visibilitytexture) setup();
            glBindTexture(GL_TEXTURE_3D, visibilitytexture);
        }

        static void bindocclusionparams()
        {
            if(visibilitywidth > 0 && visibilityheight > 0 && visibilitydepth > 0 && worldsize > 0)
            {
                float invworld = 1.0f/float(worldsize);
                GLOBALPARAMF(skyocclscale, invworld*(1.0f - 1.0f/visibilitywidth), invworld*(1.0f - 1.0f/visibilityheight),
                             invworld*(1.0f - 1.0f/visibilitydepth));
                GLOBALPARAMF(skyoccloffset, 0.5f/visibilitywidth, 0.5f/visibilityheight, 0.5f/visibilitydepth);
            }
            else
            {
                GLOBALPARAMF(skyocclscale, 0.0f, 0.0f, 0.0f);
                GLOBALPARAMF(skyoccloffset, 0.0f, 0.0f, 0.0f);
            }
        }

        void binddeferred(bool directional)
        {
            bindtexture(12);
            bindocclusionparams();
            vec colors[6];
            vec2 front;
            getcubetints(colors, front);
            GLOBALPARAM(skylf, colors[0]);
            GLOBALPARAM(skyrt, colors[1]);
            GLOBALPARAM(skybk, colors[2]);
            GLOBALPARAM(skyft, colors[3]);
            GLOBALPARAM(skydn, colors[4]);
            GLOBALPARAM(skyup, colors[5]);
            GLOBALPARAMF(skyfront, front.x, front.y);
            GLOBALPARAMF(skyambientparams, (drawtex || (editmode && fullbright)) ? 0.0f : clamp(skycubelight, 0.0f, 4.0f),
                         clamp(skycubelightmin, 0.0f, 1.0f));

            if(directional)
            {
                if(!drawtex && editmode && fullbright) GLOBALPARAMF(skylightcolor, 0, 0, 0);
                else
                {
                    float lightscale = 2.0f*ldrscaleb;
                    GLOBALPARAMF(skylightcolor, 2*giaoscale*skylight.x*lightscale*skylightscale,
                                 2*giaoscale*skylight.y*lightscale*skylightscale, 2*giaoscale*skylight.z*lightscale*skylightscale);
                }
            }
        }

        void bindvolumetric(int unit)
        {
            bindtexture(unit);
            bindocclusionparams();
            float lightscale = 2.0f*ldrscaleb;
            GLOBALPARAMF(cvolambientcolor, giaoscale*skylight.x*lightscale*skylightscale,
                         giaoscale*skylight.y*lightscale*skylightscale, giaoscale*skylight.z*lightscale*skylightscale);
        }

        vec ambientcolor()
        {
            return skylight.tocolor().mul(skylightscale);
        }
    }
}
