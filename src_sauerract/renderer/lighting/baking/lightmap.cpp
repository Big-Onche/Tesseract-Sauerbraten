#include "lightmapinternal.h"
#include "../probes/probes.h"
#include "../../hmm.h"

namespace renderer::lighting::baking
{
    namespace
    {
        LightmapLayout layout;
        uint64_t revision;
        bool pending, report, loadqueued;
        int allocation = -1;
    }

    LightmapProfile::LightmapProfile(profiling::Pass pass, bool enabled)
        : pass(pass), frame(enabled ? profiling::track(pass) : 0), start(frame ? SDL_GetPerformanceCounter() : 0)
    {
    }

    LightmapProfile::~LightmapProfile()
    {
        if(frame) profiling::record(frame, pass, 1000.0*(SDL_GetPerformanceCounter() - start)/SDL_GetPerformanceFrequency());
    }

    void invalidatelightmaps()
    {
        if(!layout.size) return;
        probes::cleanup();
        resetlightmapbakes(false);
        cleanuplightmapdebug();
        cleanuplightmappages(layout);
        layout = LightmapLayout();
        pending = true;
        allocation = -1;
    }

    void unloadlightmaps()
    {
        invalidatelightmaps();
        resetlightmapbakes(true);
        pending = report = loadqueued = false;
        allocation = -1;
    }

    VARFP(lightmaps, 0, 0, 1,
    {
        if(!lightmaps) unloadlightmaps();
        else if(!layout.size) pending = true;
    });
    FVARFP(lightmapdensity, 1.0f, 8.0f, 256.0f, invalidatelightmaps());
    ICOMMAND(lightmaptexelsize, "fN", (float *size, int *numargs),
    {
        if(*numargs && *size != lightmapdensity) setfvar("lightmapdensity", *size);
        floatret(lightmapdensity);
    });
    VARFP(lightmapatlassize, 64, 512, 2048, invalidatelightmaps());
    VARFP(lightmappadding, 0, 2, 16, invalidatelightmaps());
    VARFP(lightmapdebug, 0, 0, 9, cleanuplightmapdebug());
    VARFP(lightmapdebugpage, 0, 0, INT_MAX, cleanuplightmapdebug());

    const LightmapLayout &lightmaplayout()
    {
        return layout;
    }

    GLuint &lightmapbaketexture(BakeSignal signal, uint page)
    {
        return signal == INDIRECT_BAKE ? layout.pages[page].indirect : layout.pages[page].sky;
    }

    namespace
    {
        void collectlightmaps(LightmapLayout &result)
        {
            LightmapProfile timer(profiling::LIGHTMAP_SURFACES);
            loopv(valist)
            {
                const vtxarray &va = *valist[i];
                if(!va.vdata || !va.edata) continue;
                const int elements = va.texs + va.blends + va.alphaback + va.alphafront + va.refract;
                uint offset = 0;
                loopj(elements)
                {
                    const elementset &element = va.texelems[j];
                    uint length;
                    const uint *indices = hmm::authoredindices(va, j, offset, length);
                    offset += length;
                    if(element.layer == LAYER_BOTTOM || element.texture == DEFAULT_SKY) continue;
                    for(uint first = 0; first + 2 < length; first += 3)
                        result.triangles.push_back({ &va, { indices[first], indices[first + 1], indices[first + 2] }, uint(j), first,
                                                     element.texture, element.layertexture, 0, 0, 0 });
                }
            }
        }

        void lightmapstats()
        {
            if(!layout.size)
            {
                conoutf("Lightmap layout unavailable. Use lightmapgenerate in a map.");
                return;
            }
            const uint64_t pagearea = uint64_t(layout.size)*layout.size, allocated = pagearea*layout.pages.size();
            uint64_t padding = 0, textures = 0;
            for(const LightmapPage &page : layout.pages)
            {
                padding += page.padding;
                textures += (page.sky != 0) + (page.indirect != 0);
            }
            const uint64_t valid = layout.texels.size(), empty = allocated - valid - padding;
            const size_t cpu = sizeof(layout) + layout.triangles.capacity()*sizeof(LightmapTriangle) +
                               layout.charts.capacity()*sizeof(LightmapChart) + layout.texels.capacity()*sizeof(LightmapTexel) +
                               layout.strata.capacity()*sizeof(LightmapStratum) +
                               layout.pages.capacity()*sizeof(LightmapPage) + layout.projections.capacity()*sizeof(LightmapPolygon) +
                               (layout.trianglecharts.capacity() + layout.charttriangles.capacity())*sizeof(uint);
            const uint64_t gpu = textures*pagearea*8 + lightmapdebugbytes();
            conoutf("Lightmaps: %llu surface triangles, %llu degenerate, %llu charts, %llu pages (%d x %d), %.3g units/texel",
                    (unsigned long long)(layout.triangles.size() - layout.degenerate), (unsigned long long)layout.degenerate,
                    (unsigned long long)layout.charts.size(), (unsigned long long)layout.pages.size(), layout.size, layout.size, layout.density);
            conoutf("Texels: %llu allocated, %llu valid, %llu padding, %llu empty (%.2f%% valid)",
                    (unsigned long long)allocated, (unsigned long long)valid, (unsigned long long)padding, (unsigned long long)empty,
                    allocated ? 100.0*valid/allocated : 0.0);
            std::vector<bool> coveredsurfaces(layout.triangles.size());
            size_t uncoveredtriangles = 0, sharedtriangles = 0, uncoveredsurfaces = 0;
            for(const LightmapTriangle &triangle : layout.triangles)
            {
                if(triangle.receivertexels) coveredsurfaces[triangle.surface] = true;
                uncoveredtriangles += !triangle.coveredtexels;
                sharedtriangles += triangle.coveredtexels && !triangle.receivertexels;
            }
            for(uint id = 0; id < layout.triangles.size(); ++id)
                uncoveredsurfaces += layout.triangles[id].surface == id && !coveredsurfaces[id];
            conoutf("Coverage: %llu surfaces with zero valid texels, %llu triangles with zero coverage, %llu triangles sharing all covered texels",
                    (unsigned long long)uncoveredsurfaces, (unsigned long long)uncoveredtriangles, (unsigned long long)sharedtriangles);
            conoutf("Coverage: %llu off-center receivers, %llu recovered UV projections",
                    (unsigned long long)layout.conservative, (unsigned long long)layout.recoveredprojections);
            conoutf("Storage: %llu CPU bytes, %llu GPU payload bytes (%llu HDR textures)",
                    (unsigned long long)cpu, (unsigned long long)gpu, (unsigned long long)textures);
            if(size_t(lightmapdebugpage) < layout.pages.size())
            {
                const LightmapPage &page = layout.pages[lightmapdebugpage];
                conoutf("Page %d: %llu valid, %llu padding, %llu empty", lightmapdebugpage,
                        (unsigned long long)page.valid, (unsigned long long)page.padding, (unsigned long long)(pagearea - page.valid - page.padding));
            }
        }
        COMMAND(lightmapstats, "");

        void lightmaptrianglecoverage(int *id)
        {
            if(*id < 0 || size_t(*id) >= layout.triangles.size())
            {
                conoutf("Lightmap triangle %d unavailable (%llu triangles).", *id, (unsigned long long)layout.triangles.size());
                return;
            }
            const LightmapTriangle &triangle = layout.triangles[*id];
            conoutf("Triangle %d, surface %u, element %u, index offset %u: %u charts, %u covered texels, %u reference receivers, UV area %.9g",
                    *id, triangle.surface, triangle.element, triangle.first, triangle.charts, triangle.coveredtexels, triangle.receivertexels,
                    0.5*lightmaparea(layout.projections[*id]));
        }
        COMMAND(lightmaptrianglecoverage, "i");

        void lightmapgenerate()
        {
            if(mainmenu || !worldroot)
            {
                conoutf("Load a map before generating lightmaps.");
                return;
            }
            setvar("lightmaps", 1);
            invalidatelightmaps();
            pending = report = true;
        }
        COMMAND(lightmapgenerate, "");

        void lightmapallocate()
        {
            if(size_t(lightmapdebugpage) < layout.pages.size()) allocation = lightmapdebugpage;
            else conoutf("Lightmap page %d is unavailable. Use lightmapstats to list the page count.", lightmapdebugpage);
        }
        COMMAND(lightmapallocate, "");
    }

    void queuemaplightingload()
    {
        loadqueued = true;
    }

    void updatelightmaps()
    {
        if(mainmenu || !worldroot || hwtexsize < 64) return;
        const bool restore = loadqueued && hassavedlightmaps();
        loadqueued = false;
        if(!lightmaps && !restore && !hasretainedlightmapdisplay() && !gibakeondemand && !lightmapvisibilitydebug) return;
        if(!layout.size || pending)
        {
            layout.revision = ++revision;
            layout.size = min(lightmapatlassize, hwtexsize);
            // Level-zero bilinear filtering needs a one-texel guard, including the diagonal tap.
            layout.padding = max(1, lightmappadding);
            layout.density = lightmapdensity;
            collectlightmaps(layout);
            projectlightmaps(layout);
            packlightmaps(layout);
            rasterlightmaps(layout);
            checkretainedlightmapdisplay();
            pending = false;
            if(report) lightmapstats();
            report = false;
        }
        if(restore)
        {
            if(!loadsavedlightmaps()) conoutf(CON_WARN, "Map lighting sidecar is incompatible or unreadable.");
            else if(!probes::loadsavedprobes()) conoutf(CON_WARN, "No compatible baked probe sidecar for these lightmaps.");
        }
        if(allocation >= 0)
        {
            if(allocatelightmappage(uint(allocation))) lightmapstats();
            else conoutf("Could not allocate HDR textures for lightmap page %d.", allocation);
            allocation = -1;
        }
    }

    void cleanuplightmappages(LightmapLayout &layout)
    {
        for(LightmapPage &page : layout.pages)
        {
            if(page.sky) glDeleteTextures(1, &page.sky);
            if(page.indirect) glDeleteTextures(1, &page.indirect);
            page.sky = page.indirect = 0;
        }
    }

    GLuint createlightmaptexture(int size, GLenum format, GLenum type, const void *pixels, bool linear)
    {
        GLint previous, unpack, rowlength, skiprows, skippixels;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowlength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skiprows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skippixels);
        if(unpack) glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, 0);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        GLint alignment;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        GLuint texture = 0;
        glGenTextures(1, &texture);
        GLint width = 0;
        if(texture)
        {
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, format, size, size, 0, GL_RGBA, type, pixels);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
        }
        glBindTexture(GL_TEXTURE_2D, GLuint(previous));
        glPixelStorei(GL_UNPACK_ROW_LENGTH, rowlength);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, skiprows);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, skippixels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        if(unpack) glBindBuffer_(GL_PIXEL_UNPACK_BUFFER, GLuint(unpack));
        if(width == size) return texture;
        if(texture) glDeleteTextures(1, &texture);
        return 0;
    }

    const LightmapPage *allocatelightmappage(uint id)
    {
        if(id >= layout.pages.size()) return nullptr;
        LightmapPage &page = layout.pages[id];
        if(page.sky && page.indirect) return &page;
        LightmapProfile cpu(profiling::LIGHTMAP_RESOURCES_CPU);
        profiling::Scope gpu(profiling::LIGHTMAP_RESOURCES_GPU);
        // L35 initializes the page before reading or filtering its contents.
        const GLuint sky = page.sky ? page.sky : createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, nullptr, true);
        if(!sky) return nullptr;
        const GLuint indirect = page.indirect ? page.indirect : createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, nullptr, true);
        if(!indirect)
        {
            if(!page.sky) glDeleteTextures(1, &sky);
            return nullptr;
        }
        page.sky = sky;
        page.indirect = indirect;
        return &page;
    }
}
