#include "lightmapinternal.h"
#include "../lighting.h"
#include "../probes/probes.h"
#include "../../hmm.h"

#include <algorithm>
#include <cfloat>
#include <set>
#include <string>

namespace renderer::lighting::baking
{
    VARF(lightmapsignaldebug, 0, 0, 22, cleanuplightmapdebug());
    VARF(lightmapraydebugsky, 0, 0, 1, invalidatelightmapraydebug());
    VAR(lightmapnearest, 0, 0, 1);
    FVAR(skybakeintensity, 0.0f, 8.0f, 16.0f);
    FVAR(gibakeintensity, 0.0f, 16.0f, 16.0f);

    namespace
    {
        constexpr int coverageview = 22;
        struct VisibilityBinding
        {
            GLint name = 0;
            GLint64 offset = 0, size = 0;
            bool enabled;

            explicit VisibilityBinding(bool enabled) : enabled(enabled)
            {
                if(!enabled) return;
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &name);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, 0, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, 0, &size);
            }

            ~VisibilityBinding()
            {
                if(!enabled) return;
                GLint generic;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                if(name && size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, 0, name, GLintptr(offset), GLsizeiptr(size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, name);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
            }
        };

        bool coveragepending;
        int coveragedisplay = 3;
        GLuint preview, signaltex, signalfbo;
        int signalwidth, signalheight;
        std::vector<GLuint> diagnosticpages;
        size_t previewbytes;
        uint64_t failedrevision;
        std::set<std::string> failedshaders;

        bool loaddebugshader(const char *name, const char *file = "sauerract/config/glsl/lighting/baking/lightmapdebug.cfg")
        {
            if(failedshaders.count(name)) return false;
            if((lookupshaderbyname(name) || execfile(file)) && setdebugshader(name)) return true;
            failedshaders.insert(name);
            conoutf(CON_ERROR, "Could not load lightmap debug shader %s.", name);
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
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[texel.triangle], texel.triangle, texel.weights);
                        if(mode == 7) color = directioncolor(vec(receiver.position).mul(2.0f/max(worldsize, 1)).sub(1.0f));
                        else color = directioncolor(mode == 8 ? receiver.geometric : receiver.shading);
                    }
                    pixels[(rect.y + texel.y)*size + rect.x + texel.x] = color;
                }
            }
            profiling::Scope gpu(profiling::LIGHTMAP_RESOURCES_GPU);
            return createlightmaptexture(size, GL_RGBA8, GL_UNSIGNED_BYTE, pixels.data(), false);
        }

        GLuint diagnostictexture(const LightmapLayout &layout, uint page, int mode)
        {
            if(diagnosticpages.empty()) diagnosticpages.resize(layout.pages.size());
            GLuint &texture = diagnosticpages[page];
            if(texture) return texture;
            std::vector<vec4> pixels(size_t(layout.size)*layout.size, vec4(0, 0, 0, 0));
            std::vector<int> dilation;
            const float scale = 1.0f/max(worldsize, 1);
            std::vector<vec4> rayvalues;
            size_t raybase = 0;
            const bool rays = mode >= 15 && mode < coverageview;
            if(rays && !lightmapraydebugvalues(lightmapraydebugsky ? SKY_BAKE : INDIRECT_BAKE, page, mode, rayvalues)) return 0;
            for(const LightmapChart &chart : layout.charts)
            {
                if(chart.page != page) continue;
                if(rays)
                {
                    for(size_t i = 0; i < chart.texels; ++i)
                    {
                        const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                        pixels[size_t(chart.atlas.y + texel.y)*layout.size + chart.atlas.x + texel.x] = rayvalues[raybase + i];
                    }
                    raybase += chart.texels;
                    continue;
                }
                lightmapdilation(layout, chart, dilation);
                std::vector<vec> values;
                if(mode == 5 || mode == 11 || mode == 12 || mode == 14)
                {
                    values.reserve(chart.texels);
                    for(size_t i = 0; i < chart.texels; ++i)
                    {
                        const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[texel.triangle], texel.triangle, texel.weights);
                        if(mode == 5) values.push_back(vec(receiver.position).mul(scale));
                        else
                        {
                            const vec &normal = mode == 11 ? receiver.shading : receiver.sampling;
                            values.push_back(vec(normal).mul(0.5f).add(0.5f));
                        }
                    }
                }
                for(size_t i = 0; i < dilation.size(); ++i)
                {
                    if(dilation[i] < 0) continue;
                    const int x = int(i%chart.atlas.w), y = int(i/chart.atlas.w);
                    const LightmapTexel &texel = layout.texels[chart.firsttexel + dilation[i]];
                    const float mask = mode == coverageview || (x == texel.x && y == texel.y) ? 1.0f : 0.5f;
                    vec color = values.empty() ? vec(1) : values[dilation[i]];
                    if(mode == 2 || mode == 9)
                    {
                        const uint triangle = texel.triangle;
                        const LightmapPoint grid = { chart.samples.x + x - layout.padding + 0.5,
                                                     chart.samples.y + y - layout.padding + 0.5 };
                        const vec2 w = lightmapweights(layout.projections[triangle], grid, false);
                        const LightmapTriangle &source = layout.triangles[triangle];
                        const vertex *v = source.array->vdata;
                        const vec &a = v[source.index[0]].pos;
                        color = vec(a).add(vec(v[source.index[1]].pos).sub(a).mul(w.x))
                                      .add(vec(v[source.index[2]].pos).sub(a).mul(w.y)).mul(scale);
                    }
                    pixels[size_t(chart.atlas.y + y)*layout.size + chart.atlas.x + x] = vec4(color.mul(mask), mask);
                }
            }
            texture = createlightmaptexture(layout.size, GL_RGBA32F, GL_FLOAT, pixels.data(), true);
            return texture;
        }

        struct WorldDebug
        {
            const LightmapLayout &layout;
            bool baked;
            int display, diagnostic;
            bool collect, fillmissing;
            uint page = ~0u;
            uint first = 0, end = 0, last = ~0u;
            uint elementfirst = 0, elementend = 0;
            LightmapPolygon lastprojection = {};
            int currentelement = -1, buffered = 0;

            void flush()
            {
                gle::end();
                gle::begin(GL_TRIANGLES);
                buffered = 0;
            }

            void uncharted(uint surface, const vec *positions)
            {
                if(!baked || (diagnostic != coverageview && lightmapvisibilitydebug != 6)) return;
                const vec normal = vec().cross(positions[0], positions[1], positions[2]).safenormalize().mul(0.5f).add(0.5f);
                loopi(3)
                {
                    gle::attrib(positions[i]);
                    gle::attrib(0.0f, 0.0f, float(surface & 0xFFFFu), float(surface >> 16));
                    gle::attrib(vec4(1, 1, 0, 0)); // Reversed bounds identify geometry with no chart.
                    gle::attrib(normal);
                    gle::attrib(vec4(0, 0, 0, 0));
                }
                buffered += 3;
                if(buffered >= 32760) flush();
            }

            void draw(uint source, const LightmapPolygon &projection, const vec *positions, bool displaced = false)
            {
                const LightmapTriangle &triangle = layout.triangles[source];
                if(projection.count != 3 || !lightmaparea(projection) || !triangle.charts)
                {
                    uncharted(triangle.surface, positions);
                    return;
                }
                const vec a = vec(positions[1]).sub(positions[0]), b = vec(positions[2]).sub(positions[0]);
                const LightmapTriangle &surface = layout.triangles[triangle.surface];
                const uint begin = displaced ? surface.firstsurfacechart : triangle.firstchart;
                const uint count = displaced ? surface.surfacecharts : triangle.charts;
                const double xmin = min(projection.points[0].x, min(projection.points[1].x, projection.points[2].x));
                const double xmax = max(projection.points[0].x, max(projection.points[1].x, projection.points[2].x));
                const double ymin = min(projection.points[0].y, min(projection.points[1].y, projection.points[2].y));
                const double ymax = max(projection.points[0].y, max(projection.points[1].y, projection.points[2].y));
                bool drawn = false;
                for(uint ref = begin; ref < begin + count; ++ref)
                {
                    const uint id = displaced ? ref : layout.trianglecharts[ref];
                    const LightmapChart &chart = layout.charts[id];
                    if(xmin >= chart.tile.x + chart.tile.w || xmax <= chart.tile.x ||
                       ymin >= chart.tile.y + chart.tile.h || ymax <= chart.tile.y) continue;
                    const LightmapPolygon polygon = cliplightmap(projection, chart.tile);
                    if(!lightmaparea(polygon)) continue;
                    if(baked)
                    {
                        const GLuint sky = display == 2 || display == 3 ? displaybakedtexture(SKY_BAKE, chart.page) : 0;
                        const GLuint gi = display == 10 ? bakedtexture(INDIRECT_BAKE, chart.page) :
                                          display == 1 || display == 3 ? displaybakedtexture(INDIRECT_BAKE, chart.page) : 0;
                        if(!sky && !gi && !diagnostic && !collect) continue;
                        if(chart.page != page)
                        {
                            gle::end();
                            const bool synthetic = diagnostic != 0 && diagnostic != 6 && diagnostic != 8 && diagnostic != 13 &&
                                                   diagnostic != coverageview;
                            const GLuint data = synthetic ? diagnostictexture(layout, chart.page, diagnostic) : sky;
                            glBindTexture(GL_TEXTURE_2D, data);
                            glActiveTexture_(GL_TEXTURE1);
                            glBindTexture(GL_TEXTURE_2D, gi);
                            if(fillmissing)
                            {
                                const GLuint rawsky = sky ? bakedtexture(SKY_BAKE, chart.page) : 0;
                                const GLuint rawgi = gi ? bakedtexture(INDIRECT_BAKE, chart.page) : 0;
                                glActiveTexture_(GL_TEXTURE6);
                                glBindTexture(GL_TEXTURE_2D, rawsky != sky ? rawsky : 0);
                                glActiveTexture_(GL_TEXTURE7);
                                glBindTexture(GL_TEXTURE_2D, rawgi != gi ? rawgi : 0);
                                LOCALPARAMI(bakeRawAvailable, rawsky != sky && rawsky != 0, rawgi != gi && rawgi != 0);
                            }
                            if(diagnostic == coverageview)
                            {
                                glActiveTexture_(GL_TEXTURE4);
                                glBindTexture(GL_TEXTURE_2D, diagnostictexture(layout, chart.page, diagnostic));
                            }
                            if(collect)
                            {
                                setlightmapvisibilityparams(chart.page, bindlightmapvisibility(chart.page, true));
                                if(lightmapvisibilitydebug)
                                {
                                    const GLuint stats = bakestatstexture(lightmapvisibilitysignal ? INDIRECT_BAKE : SKY_BAKE, chart.page);
                                    glActiveTexture_(GL_TEXTURE5);
                                    glBindTexture(GL_TEXTURE_2D, stats);
                                    LOCALPARAMI(bakeVisibilityHasStats, stats != 0);
                                }
                            }
                            glActiveTexture_(GL_TEXTURE0);
                            LOCALPARAMI(giBakeAvailable, data != 0, gi != 0);
                            gle::begin(GL_TRIANGLES);
                            buffered = 0;
                            page = chart.page;
                        }
                    }
                    vec color = colorvalue(chartcolor(lightmapdebug == 3 || diagnostic == 10 ? chart.page : id));
                    if(diagnostic == 6 || (baked && (diagnostic == 0 || diagnostic == coverageview)))
                    {
                        const vertex *v = triangle.array->vdata;
                        color.cross(v[triangle.index[0]].pos, v[triangle.index[1]].pos, v[triangle.index[2]].pos)
                            .safenormalize().mul(0.5f).add(0.5f);
                    }
                    const float scale = 1.0f/layout.size;
                    const vec4 bounds((chart.atlas.x + 0.5f)*scale, (chart.atlas.y + 0.5f)*scale,
                                      (chart.atlas.x + chart.atlas.w - 0.5f)*scale, (chart.atlas.y + chart.atlas.h - 0.5f)*scale);
                    if(baked)
                    {
                        // Keep the receiver's original triangle for raster depth interpolation.
                        // Only the tile edges that split this triangle need a fragment clip.
                        const float right = float(chart.tile.x + chart.tile.w), top = float(chart.tile.y + chart.tile.h);
                        const vec4 tile(xmin < chart.tile.x ? float(chart.tile.x) : -FLT_MAX, ymin < chart.tile.y ? float(chart.tile.y) : -FLT_MAX,
                                        xmax > right ? right : FLT_MAX, ymax > top ? top : FLT_MAX);
                        loopi(3)
                        {
                            const LightmapPoint &point = projection.points[i];
                            const vec2 uv = lightmapatlasuv(layout, chart, point);
                            gle::attrib(positions[i]);
                            gle::attrib(uv.x, uv.y, float(point.x), float(point.y));
                            gle::attrib(bounds);
                            gle::attrib(color, float(id));
                            gle::attrib(tile);
                        }
                        buffered += 3;
                    }
                    else
                    {
                        const auto emit = [&](const LightmapPoint &point)
                        {
                            const vec2 weights = lightmapweights(projection, point), uv = lightmapatlasuv(layout, chart, point);
                            gle::attrib(vec(positions[0]).add(vec(a).mul(weights.x)).add(vec(b).mul(weights.y)));
                            gle::attrib(uv.x, uv.y, float(point.x), float(point.y));
                            gle::attrib(color);
                        };
                        for(int i = 1; i + 1 < polygon.count; ++i)
                        {
                            emit(polygon.points[0]);
                            emit(polygon.points[i]);
                            emit(polygon.points[i + 1]);
                            buffered += 3;
                        }
                    }
                    drawn = true;
                    if(buffered >= 32760) flush();
                }
                if(!drawn) uncharted(triangle.surface, positions);
            }

            bool sharesbase(uint id, int element, const vec &base, const vec &geometric, float tolerance, bool uncharted = false) const
            {
                const LightmapTriangle &triangle = layout.triangles[id];
                if(triangle.element != uint(element) || bool(triangle.charts) == uncharted) return false;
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
                    auto findsource = [&](bool uncharted)
                    {
                        for(uint id = debug.elementfirst; id < debug.elementend; ++id)
                            if(debug.sharesbase(id, element, center, normal, tolerance, uncharted)) return id;
                        return ~0u;
                    };
                    debug.last = findsource(false);
                    if(debug.last == ~0u)
                    {
                        if(debug.diagnostic != coverageview) return;
                        debug.last = findsource(true);
                    }
                    if(debug.last != ~0u) debug.lastprojection = debug.layout.projections[debug.last];
                }
                const float distance = max(hmmdistance, 0.0f), blend = min(max(hmmfadedistance, 0.0f), distance);
                vec positions[3];
                loopi(3)
                {
                    const vec &base = vertices[i].base;
                    const float range = distance - camera1->o.dist(base);
                    const float fade = blend > 0 ? clamp(range/blend, 0.0f, 1.0f) : float(range >= 0);
                    positions[i] = vec(base).add(vec(vertices[i].offset).mul(fade*hmmglobalscale));
                }
                if(debug.last == ~0u)
                {
                    debug.uncharted(~0u, positions);
                    return;
                }
                const LightmapTriangle &source = debug.layout.triangles[debug.last];
                LightmapPolygon projection = {};
                if(source.charts) loopi(3)
                    projection.points[projection.count++] = lightmapgridpoint(debug.lastprojection, lightmapbaseweights(source, vertices[i].base));
                debug.draw(debug.last, projection, positions, true);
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
                    draw(id, layout.projections[id], positions);
                }
            }
        };
        void drawworldcharts(const LightmapLayout &layout, bool baked, int display, int diagnostic = 0, bool collect = false,
                             bool fillmissing = false)
        {
            gle::defvertex();
            gle::deftexcoord0(4);
            gle::defcolor(baked ? 4 : 3);
            if(baked)
            {
                gle::deftexcoord1(4);
                gle::defnormal(4);
            }
            gle::begin(GL_TRIANGLES);
            WorldDebug debug = { layout, baked, display, diagnostic, collect, fillmissing };
            while(debug.first < layout.triangles.size())
            {
                const vtxarray *array = layout.triangles[debug.first].array;
                debug.end = debug.first + 1;
                while(debug.end < layout.triangles.size() && layout.triangles[debug.end].array == array) ++debug.end;
                debug.region();
                debug.first = debug.end;
            }
            gle::end();
        }

        bool setupsignal()
        {
            if(signaltex && signalwidth == vieww && signalheight == viewh) return true;
            if(!signaltex) glGenTextures(1, &signaltex);
            if(!signalfbo) glGenFramebuffers_(1, &signalfbo);
            GLint texture, unpack;
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &texture);
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
            glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, 0);
            glBindTexture(GL_TEXTURE_RECTANGLE, signaltex);
            glTexImage2D(GL_TEXTURE_RECTANGLE, 0, GL_RGBA16F, vieww, viewh, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindTexture(GL_TEXTURE_RECTANGLE, texture);
            glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, unpack);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, signalfbo);
            glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, signaltex, 0);
            if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
            signalwidth = vieww;
            signalheight = viewh;
            return true;
        }

        uint reportsurface(const LightmapLayout &layout, const vec4 &pixel)
        {
            if(pixel.x < 0) return (uint(pixel.z) << 16) | uint(pixel.y);
            return layout.charts[uint(pixel.x)].surface;
        }

        void reportframe(const LightmapLayout &layout, GLuint buffer, int display)
        {
            std::vector<vec4> pixels(size_t(vieww)*viewh);
            GLint readfbo, pack;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readfbo);
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, signalfbo);
            glReadBuffer(GL_COLOR_ATTACHMENT1);
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, 0);
            const GLenum settings[] = { GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES, GL_PACK_ALIGNMENT };
            GLint previous[sizeof(settings)/sizeof(*settings)];
            loopi(sizeof(settings)/sizeof(*settings))
            {
                glGetIntegerv(settings[i], &previous[i]);
                glPixelStorei(settings[i], i == 4 ? 4 : 0);
            }
            glReadPixels(0, 0, vieww, viewh, GL_RGBA, GL_FLOAT, pixels.data());
            loopi(sizeof(settings)/sizeof(*settings)) glPixelStorei(settings[i], previous[i]);
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, pack);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, readfbo);
            glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, 0);
            glDrawBuffer(GL_COLOR_ATTACHMENT0);
            glDeleteRenderbuffers_(1, &buffer);

            size_t visible = 0, uncharted = 0, invalid = 0, sky = 0, gi = 0, zero = 0, unmatched = 0;
            std::set<uint> fallbacks;
            for(const vec4 &pixel : pixels)
            {
                const int flags = int(pixel.w);
                if(!(flags & 16)) continue;
                ++visible;
                uncharted += bool(flags & 1);
                invalid += bool(flags & 2);
                sky += bool(flags & 4);
                gi += bool(flags & 8);
                zero += bool(flags & 32);
                if(flags & 12)
                {
                    const uint surface = reportsurface(layout, pixel);
                    if(surface == ~0u) ++unmatched;
                    else fallbacks.insert(surface);
                }
            }
            conoutf("Lightmap frame (%s): %llu world pixels, %llu without a chart, %llu sampling invalid atlas regions",
                    display == 1 || display == 10 ? "GI" : display == 2 ? "sky" : "sky + GI",
                    (unsigned long long)visible, (unsigned long long)uncharted, (unsigned long long)invalid);
            conoutf("Lightmap frame: %llu pixels using sky fallback, %llu missing GI, %llu with sampled zero irradiance",
                    (unsigned long long)sky, (unsigned long long)gi, (unsigned long long)zero);
            conoutf("Lightmap frame: %llu visible surfaces with fallback or missing GI, %llu unmatched displaced pixels",
                    (unsigned long long)fallbacks.size(), (unsigned long long)unmatched);

            const vec4 &aim = pixels[size_t(viewh/2)*vieww + vieww/2];
            const int flags = int(aim.w);
            if(!(flags & 16)) conoutf("Lightmap crosshair: no depth-matched bake surface.");
            else if(flags & 1)
            {
                const uint surface = reportsurface(layout, aim);
                if(surface == ~0u) conoutf("Lightmap crosshair: displaced geometry has no matching authored triangle.");
                else conoutf("Lightmap crosshair: surface %u has no chart.", surface);
            }
            else
            {
                const uint id = uint(aim.x);
                const LightmapChart &chart = layout.charts[id];
                conoutf("Lightmap crosshair: surface %u, chart %u, page %u, texel %d/%d",
                        chart.surface, id, chart.page, int(aim.y), int(aim.z));
                conoutf("Lightmap crosshair: %s%s%s%s", flags & 2 ? "invalid atlas taps" : "valid atlas taps",
                        flags & 4 ? ", sky fallback" : "", flags & 8 ? ", missing GI" : "",
                        flags & 32 ? ", sampled zero irradiance" : "");
            }
        }

        void lightmapcoverageframe(int *display)
        {
            if(!lightmaplayout().size)
            {
                conoutf("Lightmap layout unavailable. Use lightmapgenerate in a map.");
                return;
            }
            coveragedisplay = *display >= 1 && *display <= 3 ? *display : 3;
            setvar("lightmapsignaldebug", coverageview);
            coveragepending = true;
        }
        COMMAND(lightmapcoverageframe, "i");
    }

    void cleanuplightmapdebug()
    {
        if(preview) glDeleteTextures(1, &preview);
        if(signaltex) glDeleteTextures(1, &signaltex);
        if(signalfbo) glDeleteFramebuffers_(1, &signalfbo);
        preview = signaltex = signalfbo = 0;
        for(GLuint texture : diagnosticpages) if(texture) glDeleteTextures(1, &texture);
        diagnosticpages.clear();
        signalwidth = signalheight = 0;
        coveragepending = false;
        previewbytes = 0;
        failedrevision = 0;
        failedshaders.clear();
    }

    size_t lightmapdebugbytes()
    {
        size_t bytes = previewbytes;
        for(GLuint texture : diagnosticpages) if(texture) bytes += size_t(lightmaplayout().size)*lightmaplayout().size*16;
        return bytes;
    }

    void invalidatelightmapraydebug()
    {
        if(lightmapsignaldebug < 15 || lightmapsignaldebug >= coverageview) return;
        for(GLuint texture : diagnosticpages) if(texture) glDeleteTextures(1, &texture);
        diagnosticpages.clear();
    }

    static int lightmapbakesignaldebugmode()
    {
        if(lightmapsignaldebug == coverageview) return coveragedisplay;
        if((gibakedebug >= 1 && gibakedebug <= 3) || gibakedebug == 10) return gibakedebug;
        if(skybakedebug == 1) return 2;
        return lightmapsignaldebug ? 3 : 0;
    }

    int lightmapbakesignalmode()
    {
        if(drawtex) return 0;
        if(const int debugmode = lightmapbakesignaldebugmode()) return debugmode;
        return lightmapvisibilityactive() || lightmapautomaticdisplay() || probes::active() ||
               (!probes::fallbackenabled() && lightmapbakepreviewactive()) ? 3 : 0;
    }

    GLuint renderlightmapbakesignal(const OpaqueInputs &inputs, bool multisampled, int display)
    {
        const GLuint depth = inputs.depth, normal = inputs.normal;
        const bool collect = lightmapvisibilityactive();
        const bool visibilitydebug = collect && lightmapvisibilitydebug != 0;
        const bool fillmissing = lightmapautomaticdisplay() && !lightmapsignaldebug && !visibilitydebug;
        const bool models = probes::active() && !multisampled && inputs.shadowoffset && !lightmapsignaldebug && !visibilitydebug && display == 3;
        const LightmapLayout &layout = lightmaplayout();
        const bool coverage = lightmapsignaldebug == coverageview;
        if(!depth || (layout.charts.empty() && (!coverage || layout.triangles.empty()))) return 0;
        bool available = lightmapsignaldebug != 0 || collect;
        for(uint i = 0; i < layout.pages.size() && !available; ++i)
            available = ((display == 2 || display == 3) && bakedtexture(SKY_BAKE, i)) ||
                        (display != 2 && bakedtexture(INDIRECT_BAKE, i));
        if(!available) return 0;

        defformatstring(name, "lightmap_baked_signal_%d_%d_%d_%d_%d", multisampled, gdepthformat, collect, visibilitydebug, fillmissing);
        if(failedshaders.count(name)) return 0;
        Shader *shader = generateshader(name, "exec sauerract/config/glsl/lighting/baking/%s.cfg; "
                                        "exec sauerract/config/glsl/lighting/baking/lightmapdebug.cfg; lightmapbakesignalshader %s %d %d %d %d",
                                        visibilitydebug ? "visibilitydebug" : "visibility",
                                        name, multisampled, collect, visibilitydebug, fillmissing);
        if(!shader || shader == nullshader)
        {
            failedshaders.insert(name);
            conoutf(CON_ERROR, "Could not load the baked lighting preview shader %s.", name);
            return 0;
        }

        const bool debug = visibilitydebug || lightmapbakesignaldebugmode() != 0;
        LightmapProfile cpu(profiling::LIGHTMAP_DEBUG_CPU, debug);
        GLint framebuffer, active, viewport[4];
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_VIEWPORT, viewport);
        if(!setupsignal())
        {
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
            return 0;
        }

        const GLenum depthtarget = multisampled ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
        const GLenum depthbinding = multisampled ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE;
        const VisibilityBinding visibility(collect);
        const GLenum targets[] = { GL_TEXTURE_2D, GL_TEXTURE_2D, depthtarget, depthtarget, models ? depthtarget : GL_TEXTURE_2D,
                                   GL_TEXTURE_2D, GL_TEXTURE_2D, GL_TEXTURE_2D };
        const GLenum bindings[] = { GL_TEXTURE_BINDING_2D, GL_TEXTURE_BINDING_2D, depthbinding, depthbinding,
                                     models ? depthbinding : GL_TEXTURE_BINDING_2D, GL_TEXTURE_BINDING_2D, GL_TEXTURE_BINDING_2D,
                                     GL_TEXTURE_BINDING_2D };
        const int units = fillmissing ? 8 : visibilitydebug ? 6 : coverage || models ? 5 : 4;
        GLint textures[8], samplers[8];
        loopi(units)
        {
            glActiveTexture_(GL_TEXTURE0 + i);
            glGetIntegerv(bindings[i], &textures[i]);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, i, &samplers[i]);
            glBindSampler_(i, 0);
        }
        glActiveTexture_(GL_TEXTURE2);
        glBindTexture(depthtarget, depth);
        glActiveTexture_(GL_TEXTURE3);
        glBindTexture(depthtarget, normal);
        glActiveTexture_(GL_TEXTURE0);

        const GLenum tests[] = { GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_BLEND };
        GLboolean enabled[sizeof(tests)/sizeof(*tests)];
        loopi(sizeof(tests)/sizeof(*tests))
        {
            enabled[i] = glIsEnabled(tests[i]);
            if(enabled[i]) glDisable(tests[i]);
        }
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, signalfbo);
        glViewport(0, 0, vieww, viewh);
        GLuint framebufferreport = 0;
        if(coverage && coveragepending)
        {
            coveragepending = false;
            GLint renderbuffer;
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
            glGenRenderbuffers_(1, &framebufferreport);
            glBindRenderbuffer_(GL_RENDERBUFFER, framebufferreport);
            glRenderbufferStorage_(GL_RENDERBUFFER, GL_RGBA32F, vieww, viewh);
            glBindRenderbuffer_(GL_RENDERBUFFER, renderbuffer);
            glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, framebufferreport);
            if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                const GLenum targets[] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                glDrawBuffers_(2, targets);
            }
            else
            {
                glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, 0);
                glDeleteRenderbuffers_(1, &framebufferreport);
                framebufferreport = 0;
                conoutf(CON_WARN, "Could not allocate the lightmap frame coverage report.");
            }
        }
        GLfloat clear[4];
        glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glClearColor(clear[0], clear[1], clear[2], clear[3]);
        shader->set();
        LOCALPARAMI(giBakeWorld, display, layout.size, lightmapsignaldebug, lightmapnearest);
        LOCALPARAMF(giBakeIntensity, gibakeskyintensity()*skybakeintensity, display == 10 ? 1.0f : gibakeintensity);
        LOCALPARAMF(bakeWorldScale, 1.0f/max(worldsize, 1));
        if(multisampled)
        {
            const vec2 sample = msaapositions.empty() ? vec2(0, 0) : vec2(msaapositions[0]).sub(0.5f);
            LOCALPARAMF(bakeSampleShift, sample.x*2.0f/vieww, sample.y*2.0f/viewh);
        }
        {
            const profiling::Pass pass = collect ? profiling::LIGHTMAP_VISIBLE :
                                         debug ? profiling::LIGHTMAP_DEBUG_GPU : profiling::LIGHTMAP_ATLAS_DRAW;
            profiling::Scope gpu(pass);
            drawworldcharts(layout, true, display, lightmapsignaldebug, collect, fillmissing);
        }
        if(collect) glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
        if(framebufferreport) reportframe(layout, framebufferreport, display);
        if(models) probes::drawsignal(inputs, 0);

        loopi(sizeof(tests)/sizeof(*tests)) if(enabled[i]) glEnable(tests[i]);
        loopi(units)
        {
            glActiveTexture_(GL_TEXTURE0 + i);
            glBindTexture(targets[i], textures[i]);
            glBindSampler_(i, samplers[i]);
        }
        glActiveTexture_(active);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        return signaltex;
    }

    void renderlightmapdebug()
    {
        const LightmapLayout &layout = lightmaplayout();
        if(drawtex || lightmapdebug < 1 || lightmapdebug > 4 || layout.charts.empty() || !loaddebugshader("lightmapworlddebug")) return;
        LightmapProfile cpu(profiling::LIGHTMAP_DEBUG_CPU);
        profiling::Scope gpu(profiling::LIGHTMAP_DEBUG_GPU);
        LOCALPARAMI(lightmapmode, lightmapdebug);
        LOCALPARAMF(lightmapdebugscale, layout.size, layout.density);
        GLint target, depthfunc;
        GLboolean depthwrite;
        GLfloat polygonfactor, polygonunits;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &target);
        glGetIntegerv(GL_DEPTH_FUNC, &depthfunc);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
        glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &polygonfactor);
        glGetFloatv(GL_POLYGON_OFFSET_UNITS, &polygonunits);
        const GLboolean depthtest = glIsEnabled(GL_DEPTH_TEST), polygonoffset = glIsEnabled(GL_POLYGON_OFFSET_FILL);
        const GLboolean stencil = glIsEnabled(GL_STENCIL_TEST);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, msaalight ? mshdrfbo : hdrfbo);
        glEnable(GL_DEPTH_TEST);
        if(stencil) glDisable(GL_STENCIL_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_FALSE);
        glPolygonOffset(-1, -1);
        glEnable(GL_POLYGON_OFFSET_FILL);
        drawworldcharts(layout, false, 0);
        if(!polygonoffset) glDisable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(polygonfactor, polygonunits);
        glDepthMask(depthwrite);
        glDepthFunc(depthfunc);
        if(stencil) glEnable(GL_STENCIL_TEST);
        if(!depthtest) glDisable(GL_DEPTH_TEST);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, target);
    }

    void drawlightmapdebug(int width, int height)
    {
        if(lightmapvisibilityatlas && lightmapvisibilitydebug && lightmapvisibilityactive())
        {
            const VisibilityBinding visibility(true);
            if(!bindlightmapvisibility(uint(lightmapdebugpage), false) ||
               !loaddebugshader("lightmapvisibilityatlasdebug", "sauerract/config/glsl/lighting/baking/visibilitydebug.cfg")) return;
            GLint old, active, sampler;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture_(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
            glGetIntegeri_v_(GL_SAMPLER_BINDING, 0, &sampler);
            glBindSampler_(0, 0);
            const GLuint stats = bakestatstexture(lightmapvisibilitysignal ? INDIRECT_BAKE : SKY_BAKE, lightmapdebugpage);
            glBindTexture(GL_TEXTURE_2D, stats);
            setlightmapvisibilityparams(lightmapdebugpage, true);
            LOCALPARAMI(bakeVisibilityHasStats, stats != 0);
            const float side = max(1.0f, min(width, height)*0.46f);
            hudquad(24, 24 + FONTH, side, side, 0, 1, 1, -1);
            glBindTexture(GL_TEXTURE_2D, old);
            glBindSampler_(0, sampler);
            glActiveTexture_(active);
            resethudshader();
            return;
        }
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
            draw_textf("Lightmap page %d unavailable (%d pages)", 24, 24, lightmapdebugpage, int(layout.pages.size()));
            return;
        }
        if(baked && bakeview != 7 && !bakedtexture(signal, lightmapdebugpage))
        {
            draw_textf("%s  |  Waiting for samples on page %d", 24, 24, gi ? "Indirect GI" : "Sky Lighting", lightmapdebugpage);
            return;
        }
        if(!loaddebugshader(baked ? "skybakeatlasdebug" : "lightmapatlasdebug")) return;
        if(!baked || bakeview == 7)
        {
            if(failedrevision == layout.revision) return;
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
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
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
