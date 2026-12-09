#include "lightmapinternal.h"
#include "../lighting.h"
#include "../../hmm.h"

#include <algorithm>
#include <cfloat>

namespace renderer::lighting::baking
{
    namespace
    {
        GLuint preview;
        size_t previewbytes;
        uint64_t failedrevision;

        bool loaddebugshader(const char *name)
        {
            const uint64_t revision = lightmaplayout().revision;
            if(failedrevision == revision) return false;
            if(!lookupshaderbyname(name) && !execfile("sauerract/config/glsl/lighting/baking/lightmapdebug.cfg"))
            {
                failedrevision = revision;
                return false;
            }
            if(setdebugshader(name)) return true;
            failedrevision = revision;
            return false;
        }

        bvec4 chartcolor(uint id)
        {
            uint hash = id + 1;
            hash ^= hash >> 16;
            hash *= 0x7feb352du;
            hash ^= hash >> 15;
            return bvec4(64 + (hash & 127), 64 + ((hash >> 8) & 127), 64 + ((hash >> 16) & 127), 255);
        }

        vec colorvalue(const bvec4 &color)
        {
            return vec(color.r, color.g, color.b).div(255.0f);
        }

        bvec4 directioncolor(const vec &direction)
        {
            const vec color = vec(direction).mul(127.5f).add(127.5f);
            return bvec4(uchar(clamp(color.x, 0.0f, 255.0f)), uchar(clamp(color.y, 0.0f, 255.0f)), uchar(clamp(color.z, 0.0f, 255.0f)), 255);
        }

        GLuint buildpreview(const LightmapLayout &layout, int mode)
        {
            LightmapProfile cpu(profiling::LIGHTMAP_RESOURCES_CPU);
            const int size = layout.size;
            std::vector<bvec4> pixels(size_t(size)*size, bvec4(14, 17, 24, 255));
            std::vector<int> dilation;
            for(uint id = 0; id < layout.charts.size(); ++id)
            {
                const LightmapChart &chart = layout.charts[id];
                if(chart.page != uint(lightmapdebugpage)) continue;
                const LightmapRect &rect = chart.atlas;
                if(mode == 5)
                {
                    bvec4 color = chartcolor(id), border(240, 240, 240, 255);
                    for(int y = 0; y < rect.h; ++y) for(int x = 0; x < rect.w; ++x)
                        pixels[(rect.y + y)*size + rect.x + x] = x && y && x + 1 < rect.w && y + 1 < rect.h ? color : border;
                    continue;
                }
                lightmapdilation(layout, chart, dilation);
                for(int y = 0; y < rect.h; ++y) for(int x = 0; x < rect.w; ++x)
                    if(dilation[y*rect.w + x] >= 0) pixels[(rect.y + y)*size + rect.x + x] = bvec4(238, 151, 51, 255);
                for(size_t i = 0; i < chart.texels; ++i)
                {
                    const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                    bvec4 color(72, 218, 145, 255);
                    if(mode >= 7)
                    {
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[chart.triangle], chart.triangle, texel.weights);
                        if(mode == 7) color = directioncolor(vec(receiver.position).mul(2.0f/max(worldsize, 1)).sub(1.0f));
                        else color = directioncolor(mode == 8 ? receiver.geometric : receiver.shading);
                    }
                    pixels[(rect.y + texel.y)*size + rect.x + texel.x] = color;
                }
            }
            profiling::Scope gpu(profiling::LIGHTMAP_RESOURCES_GPU);
            return createlightmaptexture(size, GL_RGBA8, GL_UNSIGNED_BYTE, pixels.data(), false);
        }

        struct WorldDebug
        {
            const LightmapLayout &layout;
            bool baked;
            int display;
            uint page = ~0u;
            uint first = 0, end = 0, last = ~0u;
            uint elementfirst = 0, elementend = 0;
            LightmapPolygon lastprojection = {};
            int currentelement = -1, buffered = 0;

            void draw(uint source, const LightmapPolygon &projection, const vec *positions)
            {
                if(projection.count != 3 || !lightmaparea(projection)) return;
                const LightmapTriangle &triangle = layout.triangles[source];
                const vec a = vec(positions[1]).sub(positions[0]), b = vec(positions[2]).sub(positions[0]);
                for(uint id = triangle.firstchart, end = id + triangle.charts; id < end; ++id)
                {
                    const LightmapChart &chart = layout.charts[id];
                    const LightmapPolygon polygon = cliplightmap(projection, chart.tile);
                    if(!lightmaparea(polygon)) continue;
                    if(baked)
                    {
                        const GLuint sky = display == 0 || display == 2 || display == 3 ? bakedtexture(SKY_BAKE, chart.page) : 0;
                        const GLuint gi = display == 1 || display == 3 || display == 10 ? bakedtexture(INDIRECT_BAKE, chart.page) : 0;
                        if(!sky && !gi) continue;
                        if(chart.page != page)
                        {
                            gle::end();
                            glBindTexture(GL_TEXTURE_2D, sky);
                            glActiveTexture_(GL_TEXTURE1);
                            glBindTexture(GL_TEXTURE_2D, gi);
                            glActiveTexture_(GL_TEXTURE0);
                            LOCALPARAMI(giBakeAvailable, sky != 0, gi != 0);
                            gle::begin(GL_TRIANGLES);
                            buffered = 0;
                            page = chart.page;
                        }
                    }
                    const vec color = colorvalue(chartcolor(lightmapdebug == 3 ? chart.page : id));
                    const float scale = 1.0f/layout.size;
                    const vec4 bounds((chart.atlas.x + 0.5f)*scale, (chart.atlas.y + 0.5f)*scale,
                                      (chart.atlas.x + chart.atlas.w - 0.5f)*scale, (chart.atlas.y + chart.atlas.h - 0.5f)*scale);
                    auto emit = [&](const LightmapPoint &point)
                    {
                        const vec2 weights = lightmapweights(projection, point), grid(float(point.x), float(point.y));
                        const vec2 uv = lightmapatlasuv(layout, chart, grid);
                        gle::attrib(vec(positions[0]).add(vec(a).mul(weights.x)).add(vec(b).mul(weights.y)));
                        gle::attrib(uv.x, uv.y, grid.x, grid.y);
                        if(baked) gle::attrib(bounds);
                        else gle::attrib(color);
                    };
                    for(int i = 1; i + 1 < polygon.count; ++i)
                    {
                        emit(polygon.points[0]);
                        emit(polygon.points[i]);
                        emit(polygon.points[i + 1]);
                        buffered += 3;
                    }
                    if(buffered >= 32760)
                    {
                        gle::end();
                        gle::begin(GL_TRIANGLES);
                        buffered = 0;
                    }
                }
            }

            bool sharesbase(uint id, int element, const vec &base, const vec &geometric, float tolerance) const
            {
                const LightmapTriangle &triangle = layout.triangles[id];
                if(triangle.element != uint(element) || !triangle.charts) return false;
                const vertex *vertices = triangle.array->vdata;
                const vec &a = vertices[triangle.index[0]].pos, &b = vertices[triangle.index[1]].pos, &c = vertices[triangle.index[2]].pos;
                loopi(3)
                {
                    if(base[i] < min(a[i], min(b[i], c[i])) - tolerance || base[i] > max(a[i], max(b[i], c[i])) + tolerance) return false;
                }
                const vec normal = vec().cross(a, b, c);
                const float length = normal.magnitude();
                if(normal.dot(geometric) < 0.9f*length || fabsf(vec(base).sub(a).dot(normal)) > tolerance*length) return false;
                const vec2 weights = lightmapbaseweights(triangle, base);
                return weights.x >= 0 && weights.y >= 0 && weights.x + weights.y <= 1;
            }

            static void displaced(int element, const hmm::stainvertex *vertices, void *data)
            {
                WorldDebug &debug = *static_cast<WorldDebug *>(data);
                const vec a = vec(vertices[1].base).sub(vertices[0].base), b = vec(vertices[2].base).sub(vertices[0].base);
                const vec normal = vec().cross(a, b).safenormalize();
                if(normal.iszero()) return;
                const vec center = vec(vertices[0].base).add(vec(a).add(b).div(3.0f));
                const float tolerance = 0.0001f + 4*FLT_EPSILON*max(fabsf(center.x), max(fabsf(center.y), fabsf(center.z)));
                if(debug.currentelement != element)
                {
                    debug.currentelement = element;
                    const auto begin = debug.layout.triangles.begin();
                    const auto first = std::lower_bound(begin + debug.first, begin + debug.end, uint(element),
                                                        [](const LightmapTriangle &triangle, uint element)
                    {
                        return triangle.element < element;
                    });
                    debug.elementfirst = uint(first - begin);
                    debug.elementend = debug.elementfirst;
                    while(debug.elementend < debug.end && debug.layout.triangles[debug.elementend].element == uint(element)) ++debug.elementend;
                }
                if(debug.last == ~0u || !debug.sharesbase(debug.last, element, center, normal, tolerance))
                {
                    uint candidate = debug.elementfirst;
                    for(; candidate < debug.elementend; ++candidate)
                        if(debug.sharesbase(candidate, element, center, normal, tolerance)) break;
                    if(candidate == debug.elementend) return;
                    debug.last = candidate;
                    debug.lastprojection = lightmapprojection(debug.layout.triangles[candidate], debug.layout.density);
                }
                const LightmapTriangle &source = debug.layout.triangles[debug.last];
                const float distance = max(hmmdistance, 0.0f), blend = min(max(hmmfadedistance, 0.0f), distance);
                LightmapPolygon projection = {};
                vec positions[3];
                loopi(3)
                {
                    const vec &base = vertices[i].base;
                    projection.points[projection.count++] = lightmapgridpoint(debug.lastprojection, lightmapbaseweights(source, base));
                    const float range = distance - camera1->o.dist(base);
                    const float fade = blend > 0 ? clamp(range/blend, 0.0f, 1.0f) : float(range >= 0);
                    positions[i] = vec(base).add(vec(vertices[i].offset).mul(fade*hmmglobalscale));
                }
                debug.draw(debug.last, projection, positions);
            }

            void region()
            {
                const vtxarray *array = layout.triangles[first].array;
                if(array->curvfc >= VFC_FOGGED || array->occluded >= OCCLUDE_BB) return;
                last = ~0u;
                currentelement = -1;
                if(hmm::visitbasegeometry(*array, displaced, this)) return;
                for(uint id = first; id < end; ++id)
                {
                    const LightmapTriangle &triangle = layout.triangles[id];
                    const vertex *vertices = array->vdata;
                    const vec positions[] = { vertices[triangle.index[0]].pos, vertices[triangle.index[1]].pos, vertices[triangle.index[2]].pos };
                    draw(id, lightmapprojection(triangle, layout.density), positions);
                }
            }
        };
    }

    void cleanuplightmapdebug()
    {
        if(preview) glDeleteTextures(1, &preview);
        preview = 0;
        previewbytes = 0;
        failedrevision = 0;
    }

    size_t lightmapdebugbytes()
    {
        return previewbytes;
    }

    void renderlightmapdebug()
    {
        const LightmapLayout &layout = lightmaplayout();
        const int display = (gibakedebug >= 1 && gibakedebug <= 3) || gibakedebug == 10 ? gibakedebug : 0;
        const bool baked = display != 0 || skybakedebug == 1;
        if(drawtex || (!baked && (lightmapdebug < 1 || lightmapdebug > 4)) || layout.charts.empty() ||
           !loaddebugshader(baked ? "skybakeworlddebug" : "lightmapworlddebug")) return;
        LightmapProfile cpu(profiling::LIGHTMAP_DEBUG_CPU);
        profiling::Scope gpu(profiling::LIGHTMAP_DEBUG_GPU);
        LOCALPARAMI(lightmapmode, lightmapdebug);
        LOCALPARAMF(lightmapdebugscale, layout.size, layout.density);
        GLint target;
        GLboolean depthwrite;
        GLfloat polygonfactor, polygonunits;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &target);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
        glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &polygonfactor);
        glGetFloatv(GL_POLYGON_OFFSET_UNITS, &polygonunits);
        const GLboolean depthtest = glIsEnabled(GL_DEPTH_TEST), polygonoffset = glIsEnabled(GL_POLYGON_OFFSET_FILL);
        const GLboolean blend = glIsEnabled(GL_BLEND);
        GLint active = 0, textures[2] = {}, samplers[2] = {};
        if(baked)
        {
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            loopi(2)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
                glGetIntegeri_v_(GL_SAMPLER_BINDING, i, &samplers[i]);
                glBindSampler_(i, 0);
            }
            glActiveTexture_(GL_TEXTURE0);
            LOCALPARAMI(giBakeWorld, display, layout.size);
            LOCALPARAMF(giBakeSkyIntensity, gibakeskyintensity());
            if(blend) glDisable(GL_BLEND);
        }
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glPolygonOffset(-1, -1);
        glEnable(GL_POLYGON_OFFSET_FILL);
        gle::defvertex();
        gle::deftexcoord0(4);
        gle::defcolor(baked ? 4 : 3);
        gle::begin(GL_TRIANGLES);
        WorldDebug debug = { layout, baked, display };
        while(debug.first < layout.triangles.size())
        {
            const vtxarray *array = layout.triangles[debug.first].array;
            debug.end = debug.first + 1;
            while(debug.end < layout.triangles.size() && layout.triangles[debug.end].array == array) ++debug.end;
            debug.region();
            debug.first = debug.end;
        }
        gle::end();
        if(!polygonoffset) glDisable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(polygonfactor, polygonunits);
        glDepthMask(depthwrite);
        if(!depthtest) glDisable(GL_DEPTH_TEST);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, GLuint(target));
        if(baked)
        {
            if(blend) glEnable(GL_BLEND);
            loopi(2)
            {
                glActiveTexture_(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_2D, textures[i]);
                glBindSampler_(i, samplers[i]);
            }
            glActiveTexture_(active);
        }
    }

    void drawlightmapdebug(int width, int height)
    {
        const bool gi = (gibakedebug >= 4 && gibakedebug <= 9) || gibakedebug == 11;
        const BakeSignal signal = gi ? INDIRECT_BAKE : SKY_BAKE;
        const int gimodes[] = { 2, 3, 4, 5, 7, 6, 8 };
        const int bakeview = gi ? gimodes[gibakedebug == 11 ? 6 : gibakedebug - 4] : skybakedebug;
        const bool baked = gi || (bakeview >= 2 && bakeview <= 7);
        const int mode = bakeview == 7 ? 6 : lightmapdebug;
        static int previewmode, previewpage;
        if(!baked && mode < 5) return;
        const LightmapLayout &layout = lightmaplayout();
        if(size_t(lightmapdebugpage) >= layout.pages.size())
        {
            if(layout.size) draw_textf("Lightmap page %d unavailable (%d pages)", 24, 24, lightmapdebugpage, int(layout.pages.size()));
            return;
        }
        if(!loaddebugshader(baked ? "skybakeatlasdebug" : "lightmapatlasdebug")) return;
        if(!baked || bakeview == 7)
        {
            if(preview && (previewmode != mode || previewpage != lightmapdebugpage)) cleanuplightmapdebug();
            if(!preview) preview = buildpreview(layout, mode);
            if(!preview)
            {
                failedrevision = layout.revision;
                conoutf("Could not allocate the lightmap atlas preview.");
                resethudshader();
                return;
            }
            previewbytes = size_t(layout.size)*layout.size*4;
            previewmode = mode;
            previewpage = lightmapdebugpage;
        }
        GLint active, binding[3], samplers[3];
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        const GLuint textures[] = { baked ? bakedtexture(signal, lightmapdebugpage) : preview, bakestatstexture(signal, lightmapdebugpage),
                                    preview };
        loopi(baked ? 3 : 1)
        {
            glActiveTexture_(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding[i]);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, i, &samplers[i]);
            glBindSampler_(i, 0);
            glBindTexture(GL_TEXTURE_2D, textures[i]);
        }
        glActiveTexture_(GL_TEXTURE0);
        if(baked)
        {
            LOCALPARAMI(skyBakeDisplay, bakeview, gi ? gibakesamples : skybakesamples, gi ? gibakeadaptive : skybakeadaptive, textures[0] != 0);
            LOCALPARAMI(giBakeAtlas, gi);
            LOCALPARAMI(skyBakePageSize, layout.size);
        }
        const float side = max(1.0f, min(width, height)*0.46f);
        {
            profiling::Scope gpu(profiling::LIGHTMAP_DEBUG_GPU);
            hudquad(24, 24 + FONTH, side, side, 0, 1, 1, -1);
        }
        loopi(baked ? 3 : 1)
        {
            glActiveTexture_(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, GLuint(binding[i]));
            glBindSampler_(i, samplers[i]);
        }
        glActiveTexture_(GLenum(active));
        resethudshader();
        const char *names[] = { "Packing", "Coverage", "World position", "Geometric normal", "Shading normal" };
        const char *bakenames[] = { "HDR Sky Lighting", "Sample count", "Convergence", "Luminance variance", "Raw E/pi", "Bake progress" };
        const char *ginames[] = { "HDR indirect GI", "Sample count", "Convergence", "Luminance variance", "Raw E/pi", "Bake progress",
                                  "Estimated standard error" };
        const char *label = gi ? ginames[bakeview - 2] : baked ? bakenames[bakeview - 2] : names[mode - 5];
        draw_textf("%s  |  Lightmap page %d / %d", 24, 24, label, lightmapdebugpage, int(layout.pages.size()) - 1);
    }
}
