#include "lightmapinternal.h"
#include "../lighting.h"
#include "../../raytracing/raytracing.h"

#include <array>
#include <memory>
#include <tuple>

namespace renderer::lighting::baking
{
    VAR(skybakesamples, 1, 256, 16777216);
    VAR(skybakebatchsize, 1, 4096, 16384);
    VAR(skybakesamplesperpass, 1, 1, 16);
    VAR(skybakeadaptive, 0, 0, 1);
    VAR(skybakedebug, 0, 0, 8);

    namespace
    {
        constexpr int tracewidth = 256, groupsize = 64;
        using Pixel = std::array<uint, 4>;
        struct Receiver
        {
            vec4 position, error, geometric, shading;
            Pixel id;
        };
        struct Moments
        {
            vec4 mean, variance;
            Pixel work;
        };
        static_assert(sizeof(Receiver) == 80 && sizeof(Moments) == 48 && sizeof(Pixel) == 16);

        struct Page
        {
            std::vector<uint> charts, paddingends;
            GLuint history = 0, pixels = 0, stats = 0;
            size_t pixelcount = 0;
        };

        struct Environment
        {
            uint geometry;
            uint64_t materials;
            uint sky, atmosphere;
            float rotation;
            vec sun;

            auto key() const
            {
                return std::tie(geometry, materials, sky, atmosphere, rotation, sun.x, sun.y, sun.z);
            }
        };

        struct Export
        {
            std::unique_ptr<stream> file;
            string path, temporary, source, destination;
            GLuint buffer = 0;
            GLsync fence = nullptr;
            uint page = 0;
            PFNGLFENCESYNCPROC fencesync = nullptr;
            PFNGLCLIENTWAITSYNCPROC pollsync = nullptr;
            PFNGLDELETESYNCPROC deletesync = nullptr;

            void close(bool discard)
            {
                file.reset();
                if(fence) deletesync(fence);
                if(buffer) glDeleteBuffers_(1, &buffer);
                if(discard && *source) remove(source);
                fence = nullptr;
                buffer = 0;
                page = 0;
                *source = 0;
            }
        } output;

        enum Run { IDLE, RUNNING, PAUSED, CANCELLED, COMPLETE };
        Run bakestate;
        Environment previous = {};
        bool haveenvironment, written, failedprogram, failedsave;
        const char *waiting = "";
        GLuint inputbuffer, batchbuffer, updateprogram, tracefbo, dummy;
        uint programticket, currentpage, firsttexel, submittedpages, samplesfloor;
        int sweepsamples, target, adaptive = -1;
        double seconds;
        Uint64 lastsubmit;
        std::vector<Page> pages;
        std::vector<Receiver> receivers;

        struct BufferBinding
        {
            GLuint index;
            GLint name;
            GLint64 offset, size;

            explicit BufferBinding(GLuint index) : index(index)
            {
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &name);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &size);
            }

            ~BufferBinding()
            {
                if(name && size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, name, GLintptr(offset), GLsizeiptr(size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, name);
            }
        };

        struct BatchBindings
        {
            GLint generic, program, active, texture, framebuffer, viewport[4], images[2][6];
            static constexpr GLenum imageparams[] = { GL_IMAGE_BINDING_NAME, GL_IMAGE_BINDING_LEVEL, GL_IMAGE_BINDING_LAYERED,
                                                      GL_IMAGE_BINDING_LAYER, GL_IMAGE_BINDING_ACCESS, GL_IMAGE_BINDING_FORMAT };

            BatchBindings()
            {
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                glGetIntegerv(GL_CURRENT_PROGRAM, &program);
                glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
                glActiveTexture_(GL_TEXTURE0);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
                glGetIntegerv(GL_VIEWPORT, viewport);
                loopi(2) loopj(6) glGetIntegeri_v_(imageparams[j], i, &images[i][j]);
            }

            ~BatchBindings()
            {
                loopi(2)
                {
                    const GLint *image = images[i];
                    if(image[0]) glBindImageTexture_(i, image[0], image[1], image[2], image[3], image[4], image[5]);
                    else glBindImageTexture_(i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8);
                }
                glUseProgram_(program);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
                glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                glBindTexture(GL_TEXTURE_2D, texture);
                glActiveTexture_(active);
            }
        };

        bool upload(GLuint &buffer, size_t bytes, const void *data, GLenum usage)
        {
            if(!buffer) glGenBuffers_(1, &buffer);
            if(!buffer) return false;
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, bytes, data, usage);
            if(glGetError() == GL_NO_ERROR) return true;
            glDeleteBuffers_(1, &buffer);
            buffer = 0;
            return false;
        }

        void resetpages()
        {
            output.close(true);
            for(uint i = 0; i < pages.size(); ++i)
            {
                const Page &page = pages[i];
                if(page.stats)
                {
                    glDeleteTextures(1, &page.stats);
                    GLuint &sky = lightmapskytexture(i);
                    glDeleteTextures(1, &sky);
                    sky = 0;
                }
                if(page.history) glDeleteBuffers_(1, &page.history);
                if(page.pixels) glDeleteBuffers_(1, &page.pixels);
            }
            pages.clear();
            currentpage = firsttexel = submittedpages = samplesfloor = 0;
            sweepsamples = target = 0;
            adaptive = -1;
            seconds = 0;
            lastsubmit = 0;
            written = failedsave = false;
        }

        void stop(Run state)
        {
            bakestate = state;
            lastsubmit = 0;
            raytracing::require(raytracing::SKY_BAKE, bakestate == RUNNING);
        }

        void start()
        {
            if(mainmenu || !worldroot || !*game::getclientmap())
            {
                conoutf("Load or save a named map before baking Sky Lighting.");
                return;
            }
            if(!physical() && !getvar("lighting"))
            {
                conoutf("Set lighting 1 before baking Sky Lighting.");
                return;
            }
            if(!getvar("lightmaps")) setvar("lightmaps", 1);
            waiting = "";
            stop(RUNNING);
        }

        bool prepareupdates()
        {
            if(updateprogram || failedprogram) return updateprogram != 0;
            if(!programticket)
            {
                std::unique_ptr<char[]> source(executestr("skybakeupdatessource"));
                if(!source || !source[0]) return false;
                const char *sources[] = { "#version 430\n", source.get() };
                programticket = queuecomputeprogram("Sky bake atlas and accumulation", sources, 2);
            }
            if(!pollcomputeprogram(programticket, updateprogram)) return false;
            failedprogram = !updateprogram;
            return updateprogram != 0;
        }

        bool preparepage(uint index, const LightmapLayout &layout, Page &page)
        {
            if(page.history) return true;
            const LightmapPage &atlas = layout.pages[index];
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if(atlas.valid*sizeof(Moments) > size_t(limit) || (atlas.valid + atlas.padding)*sizeof(Pixel) > size_t(limit)) return false;
            LightmapProfile cpu(profiling::SKYBAKE_RECEIVERS);
            std::vector<Pixel> pixels(atlas.valid + atlas.padding);
            std::vector<int> dilation;
            page.paddingends.assign(atlas.valid + 1, 0);
            uint base = 0;
            for(uint id : page.charts)
            {
                const LightmapChart &chart = layout.charts[id];
                for(uint i = 0; i < chart.texels; ++i)
                {
                    const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                    pixels[base + i] = { uint(chart.atlas.x + texel.x), uint(chart.atlas.y + texel.y), base + i, 0 };
                }
                if(layout.padding)
                {
                    lightmapdilation(layout, chart, dilation);
                    for(uint i = 0; i < dilation.size(); ++i)
                    {
                        if(dilation[i] < 0) continue;
                        const uint source = base + uint(dilation[i]), x = chart.atlas.x + i%chart.atlas.w, y = chart.atlas.y + i/chart.atlas.w;
                        if(pixels[source][0] != x || pixels[source][1] != y) ++page.paddingends[source + 1];
                    }
                }
                base += uint(chart.texels);
            }
            for(size_t i = 1; i < page.paddingends.size(); ++i) page.paddingends[i] += page.paddingends[i - 1];
            if(atlas.padding)
            {
                std::vector<uint> next = page.paddingends;
                base = 0;
                for(uint id : page.charts)
                {
                    const LightmapChart &chart = layout.charts[id];
                    lightmapdilation(layout, chart, dilation);
                    for(uint i = 0; i < dilation.size(); ++i)
                    {
                        if(dilation[i] < 0) continue;
                        const uint source = base + uint(dilation[i]), x = chart.atlas.x + i%chart.atlas.w, y = chart.atlas.y + i/chart.atlas.w;
                        if(pixels[source][0] != x || pixels[source][1] != y)
                            pixels[atlas.valid + next[source]++] = { x, y, source, 1 };
                    }
                    base += uint(chart.texels);
                }
            }

            const std::vector<uint> zero(max(atlas.valid*sizeof(Moments)/4, size_t(layout.size)*layout.size*4), 0);
            if(!upload(page.pixels, pixels.size()*sizeof(Pixel), pixels.data(), GL_STATIC_DRAW)) return false;
            if(!upload(page.history, atlas.valid*sizeof(Moments), zero.data(), GL_DYNAMIC_COPY))
            {
                glDeleteBuffers_(1, &page.pixels);
                page.pixels = 0;
                return false;
            }
            GLuint &sky = lightmapskytexture(index);
            const GLuint baked = createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, zero.data(), true);
            page.stats = createlightmaptexture(layout.size, GL_RGBA32F, GL_FLOAT, zero.data(), false);
            if(!baked || !page.stats)
            {
                if(baked) glDeleteTextures(1, &baked);
                if(page.stats) glDeleteTextures(1, &page.stats);
                glDeleteBuffers_(1, &page.history);
                glDeleteBuffers_(1, &page.pixels);
                page.history = page.pixels = page.stats = 0;
                return false;
            }
            if(sky) glDeleteTextures(1, &sky);
            sky = baked;
            page.pixelcount = pixels.size();
            return true;
        }

        void reconstruct(const LightmapLayout &layout, const Page &page, uint first, uint count)
        {
            LightmapProfile timer(profiling::SKYBAKE_RECEIVERS);
            receivers.clear();
            receivers.reserve(count);
            uint base = 0;
            for(uint id : page.charts)
            {
                const LightmapChart &chart = layout.charts[id];
                const uint end = base + uint(chart.texels);
                if(end > first)
                {
                    for(uint index = max(base, first); index < min(end, first + count); ++index)
                    {
                        const size_t texelid = chart.firsttexel + index - base;
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[chart.triangle], chart.triangle,
                                                                           layout.texels[texelid].weights);
                        receivers.push_back({ vec4(receiver.position, 0), vec4(receiver.positionerror, 0), vec4(receiver.geometric, 0),
                                              vec4(receiver.shading, 0), { uint(texelid), id, 0, 0 } });
                    }
                }
                if(end >= first + count) break;
                base = end;
            }
        }

        bool preparetracefbo()
        {
            if(tracefbo) return true;
            dummy = createlightmaptexture(tracewidth, GL_RGBA8, GL_UNSIGNED_BYTE, nullptr, false);
            if(!dummy) return false;
            glGenFramebuffers_(1, &tracefbo);
            if(tracefbo)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
                glFramebufferTexture2D_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dummy, 0);
                if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
                glDeleteFramebuffers_(1, &tracefbo);
            }
            glDeleteTextures(1, &dummy);
            tracefbo = dummy = 0;
            return false;
        }

        void dispatch(int stage, uint first, uint count, profiling::Pass pass)
        {
            if(!count) return;
            profiling::Scope timer(pass);
            glUniform1i_(glGetUniformLocation_(updateprogram, "skyBakeStage"), stage);
            constexpr uint maxrecords = 65535*groupsize;
            while(count)
            {
                const uint batch = min(count, maxrecords);
                glUniform1i_(glGetUniformLocation_(updateprogram, "skyBakePixelBase"), first);
                glUniform1i_(glGetUniformLocation_(updateprogram, "skyBakePixelCount"), batch);
                glDispatchCompute_((batch + groupsize - 1)/groupsize, 1, 1);
                first += batch;
                count -= batch;
            }
        }

        bool writeheader(const LightmapLayout &layout)
        {
            stream &file = *output.file;
            if(!file.putstring("SLMP") || !file.putlil<uint>(1) || !file.putlil<uint>(layout.size) || !file.putlil<uint>(layout.pages.size()) ||
               !file.putlil(layout.density) || !file.putlil<uint>(layout.padding) || !file.putlil<uint>(layout.charts.size())) return false;
            for(const LightmapChart &chart : layout.charts)
            {
                if(!file.putlil(chart.page) || !file.putlil(chart.triangle)) return false;
                for(const LightmapRect &rect : { chart.tile, chart.atlas })
                    if(!file.putlil(rect.x) || !file.putlil(rect.y) || !file.putlil(rect.w) || !file.putlil(rect.h)) return false;
                const LightmapTriangle &triangle = layout.triangles[chart.triangle];
                for(uint index : triangle.index)
                {
                    const vec &pos = triangle.array->vdata[index].pos;
                    if(!file.putlil(pos.x) || !file.putlil(pos.y) || !file.putlil(pos.z)) return false;
                }
            }
            return true;
        }

        bool beginsave(const LightmapLayout &layout)
        {
            output.fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            output.pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            output.deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            if(!output.fencesync || !output.pollsync || !output.deletesync || !glMapBufferRange_ || !glUnmapBuffer_) return false;
            string map;
            copystring(map, game::getclientmap());
            fixmapname(map);
            if(!*map || map[0] == '/' || map[0] == '\\') return false;
            formatstring(output.path, "sauerract/maps/%s.lmap", map);
            formatstring(output.temporary, "%s.%llu.tmp", output.path, (unsigned long long)SDL_GetPerformanceCounter());
            path(output.path);
            path(output.temporary);
            output.file.reset(openfile(output.temporary, "wb"));
            if(!output.file) return false;
            copystring(output.source, findfile(output.temporary, "wb"));
            copystring(output.destination, findfile(output.path, "wb"));
            glGenBuffers_(1, &output.buffer);
            return output.buffer && writeheader(layout);
        }

        bool savepage(const LightmapLayout &layout)
        {
            const size_t components = size_t(layout.size)*layout.size*4, bytes = components*sizeof(ushort);
            const GLuint sky = skybakedtexture(output.page);
            if(!sky)
            {
                if(layout.pages[output.page].valid) return false;
                const std::vector<ushort> empty(components, 0);
                ++output.page;
                return output.file->write(empty.data(), bytes) == bytes;
            }
            GLint pack;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, output.buffer);
            bool success = true;
            if(output.fence)
            {
                const GLenum state = output.pollsync(output.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                if(state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED)
                {
                    const ushort *pixels = static_cast<const ushort *>(glMapBufferRange_(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
                    if(pixels)
                    {
                        if(islittleendian()) success = output.file->write(pixels, bytes) == bytes;
                        else
                        {
                            std::vector<ushort> little(pixels, pixels + components);
                            lilswap(little.data(), components);
                            success = output.file->write(little.data(), bytes) == bytes;
                        }
                        success = (glUnmapBuffer_(GL_PIXEL_PACK_BUFFER) != GL_FALSE) && success;
                    }
                    else success = false;
                    output.deletesync(output.fence);
                    output.fence = nullptr;
                    ++output.page;
                }
                else success = state == GL_TIMEOUT_EXPIRED;
            }
            else
            {
                GLint texture;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
                glBindTexture(GL_TEXTURE_2D, sky);
                glBufferData_(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
                const GLenum settings[] = { GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES, GL_PACK_ALIGNMENT };
                GLint previous[sizeof(settings)/sizeof(*settings)];
                loopi(sizeof(settings)/sizeof(*settings))
                {
                    glGetIntegerv(settings[i], &previous[i]);
                    glPixelStorei(settings[i], i == 4 ? 4 : 0);
                }
                glMemoryBarrier_(GL_TEXTURE_UPDATE_BARRIER_BIT);
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
                success = glGetError() == GL_NO_ERROR;
                if(success) output.fence = output.fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                loopi(sizeof(settings)/sizeof(*settings)) glPixelStorei(settings[i], previous[i]);
                glBindTexture(GL_TEXTURE_2D, texture);
                success = success && output.fence;
            }
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, pack);
            return success;
        }

        void skybakestatus()
        {
            const LightmapLayout &layout = lightmaplayout();
            uint64_t processed = 0, finished = 0, samples = 0, rays = 0, invalid = 0, bytes = 0;
            if(submittedpages)
            {
                GLint buffer;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &buffer);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                std::vector<Moments> history;
                for(uint i = 0; i < pages.size(); ++i)
                {
                    const Page &page = pages[i];
                    if(!page.history) continue;
                    history.resize(layout.pages[i].valid);
                    glBindBuffer_(GL_SHADER_STORAGE_BUFFER, page.history);
                    glGetBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, history.size()*sizeof(Moments), history.data());
                    bytes += history.size()*sizeof(Moments) + page.pixelcount*sizeof(Pixel) + size_t(layout.size)*layout.size*24;
                    for(const Moments &texel : history)
                    {
                        const uint count = uint(texel.mean.w);
                        processed += count > 0;
                        finished += count >= uint(skybakesamples) || (skybakeadaptive && texel.variance.w > 0);
                        samples += count;
                        rays += texel.work[0];
                        invalid += texel.work[1];
                    }
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
                bytes += size_t(receivers.size())*(sizeof(Receiver) + sizeof(Moments)) + size_t(tracewidth)*tracewidth*4;
                if(output.buffer) bytes += size_t(layout.size)*layout.size*8;
            }
            const size_t valid = layout.texels.size();
            const char *states[] = { "idle", "running", "paused", "cancelled", "complete" };
            conoutf("Sky bake %s: %llu/%llu initialized, %llu converged (%.2f%%), %u/%u pages touched", states[bakestate],
                    (unsigned long long)processed, (unsigned long long)valid, (unsigned long long)finished,
                    valid ? 100.0*finished/valid : 0, submittedpages, uint(layout.pages.size()));
            conoutf("%llu samples, %.2f per texel, %llu AnyHit queries, %llu invalid samples, %.0f samples/s, %llu GPU payload bytes",
                    (unsigned long long)samples, valid ? double(samples)/valid : 0, (unsigned long long)rays, (unsigned long long)invalid,
                    seconds > 0 ? samples/seconds : 0, (unsigned long long)bytes);
            if(*waiting) conoutf("Sky bake %s.", waiting);
        }
        COMMAND(skybakestatus, "");
        ICOMMAND(bakesky, "", (), start());
        ICOMMAND(resumeskybake, "", (), start());
        ICOMMAND(pauseskybake, "", (), { if(bakestate == RUNNING) stop(PAUSED); });
        ICOMMAND(cancelskybake, "", (), { if(bakestate == RUNNING || bakestate == PAUSED) stop(CANCELLED); });
        ICOMMAND(clearskybake, "", (), clearskybake(true));
        ICOMMAND(saveskybake, "", (),
        {
            if(bakestate == COMPLETE) written = failedsave = false;
            else conoutf("Finish the sky bake before saving its atlas.");
        });
    }

    void clearskybake(bool unload)
    {
        resetpages();
        haveenvironment = false;
        if(!unload && bakestate == COMPLETE) stop(CANCELLED);
        if(!unload) return;
        stop(IDLE);
        waiting = "";
        if(programticket) cancelcomputeprogram(programticket);
        if(updateprogram) glDeleteProgram_(updateprogram);
        if(tracefbo) glDeleteFramebuffers_(1, &tracefbo);
        if(dummy) glDeleteTextures(1, &dummy);
        if(inputbuffer) glDeleteBuffers_(1, &inputbuffer);
        if(batchbuffer) glDeleteBuffers_(1, &batchbuffer);
        updateprogram = tracefbo = dummy = inputbuffer = batchbuffer = 0;
        failedprogram = false;
        std::vector<Receiver>().swap(receivers);
    }

    bool skybakewatching()
    {
        return bakestate != IDLE;
    }

    bool skybakerunning()
    {
        return bakestate == RUNNING;
    }

    void skybakewaiting(const char *reason)
    {
        if(!strcmp(waiting, reason)) return;
        waiting = reason;
        if(*waiting) conoutf("Sky bake %s.", waiting);
    }

    bool skybakeenvironment(uint geometry, uint64_t materials, uint sky, uint atmosphere, float rotation, const vec &sun)
    {
        const Environment environment = { geometry, materials, sky, atmosphere, rotation, sun };
        if(haveenvironment && previous.key() != environment.key())
        {
            resetpages();
            if(bakestate == COMPLETE) stop(CANCELLED);
            skybakewaiting("discarded samples after a change to the static scene or sky source");
        }
        previous = environment;
        haveenvironment = true;
        if(bakestate != RUNNING) return false;
        if(!skybakeadaptive && adaptive > 0) samplesfloor = 0;
        if(target != skybakesamples || adaptive != skybakeadaptive)
        {
            output.close(true);
            written = failedsave = false;
            currentpage = firsttexel = 0;
            target = skybakesamples;
            adaptive = skybakeadaptive;
            sweepsamples = 0;
        }
        if(samplesfloor >= uint(target))
        {
            stop(COMPLETE);
            conoutf("Sky bake complete. Saving HDR atlas.");
            return false;
        }
        return true;
    }

    GLuint skybakedtexture(uint page)
    {
        return page < pages.size() && pages[page].stats ? lightmaplayout().pages[page].sky : 0;
    }

    GLuint skybakestatstexture(uint page)
    {
        return page < pages.size() ? pages[page].stats : 0;
    }

    bool skybakeworlddebug()
    {
        return skybakedebug == 1 && submittedpages != 0;
    }

    void skybakebatch(Shader &trace)
    {
        const LightmapLayout &layout = lightmaplayout();
        if(layout.texels.empty())
        {
            skybakewaiting("found no lightmap receivers");
            stop(CANCELLED);
            return;
        }
        if(!prepareupdates())
        {
            skybakewaiting(failedprogram ? "could not compile the atlas update program" : "is preparing the atlas update program");
            if(failedprogram) stop(PAUSED);
            return;
        }
        if(pages.empty())
        {
            pages.resize(layout.pages.size());
            for(uint i = 0; i < layout.charts.size(); ++i)
                if(layout.charts[i].texels) pages[layout.charts[i].page].charts.push_back(i);
        }
        while(currentpage < pages.size() && pages[currentpage].charts.empty()) ++currentpage;
        if(currentpage == pages.size())
        {
            currentpage = 0;
            samplesfloor += sweepsamples;
            sweepsamples = 0;
            return;
        }
        const Uint64 started = SDL_GetPerformanceCounter();
        const BatchBindings bindings;
        const BufferBinding history(0), input(1), batch(2), pixels(3);
        Page &page = pages[currentpage];
        const uint valid = uint(layout.pages[currentpage].valid), count = min(uint(skybakebatchsize), valid - firsttexel);
        if(!sweepsamples) sweepsamples = min(skybakesamplesperpass, target - int(samplesfloor));
        if(!preparetracefbo() || !preparepage(currentpage, layout, page))
        {
            skybakewaiting("could not allocate GPU resources for this page");
            stop(PAUSED);
            return;
        }
        reconstruct(layout, page, firsttexel, count);
        if(!upload(inputbuffer, count*sizeof(Receiver), receivers.data(), GL_STREAM_DRAW) ||
           !upload(batchbuffer, count*sizeof(Moments), nullptr, GL_DYNAMIC_COPY))
        {
            skybakewaiting("could not allocate GPU batch buffers");
            stop(PAUSED);
            return;
        }
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, page.history);
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 1, inputbuffer);
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, batchbuffer);
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, page.pixels);
        glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
        glViewport(0, 0, tracewidth, (count + tracewidth - 1)/tracewidth);
        trace.set();
        LOCALPARAMI(skyBakeBatch, firsttexel, count, sweepsamples, target);
        LOCALPARAMI(skyBakeAdaptive, adaptive);
        {
            profiling::Scope timer(profiling::SKYBAKE_TRACE);
            screenquad();
        }
        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram_(updateprogram);
        glUniform4i_(glGetUniformLocation_(updateprogram, "skyBakeBatch"), firsttexel, count, sweepsamples, target);
        dispatch(0, 0, count, profiling::SKYBAKE_ACCUMULATE);
        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
        if(adaptive)
        {
            dispatch(1, 0, count, profiling::SKYBAKE_ADAPTIVE);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        glBindImageTexture_(0, skybakedtexture(currentpage), 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
        glBindImageTexture_(1, page.stats, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
        dispatch(2, firsttexel, count, profiling::SKYBAKE_ATLAS);
        dispatch(2, valid + page.paddingends[firsttexel], page.paddingends[firsttexel + count] - page.paddingends[firsttexel],
                 profiling::SKYBAKE_PADDING);
        glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        submittedpages = max(submittedpages, currentpage + 1);
        firsttexel += count;
        if(firsttexel == valid)
        {
            ++currentpage;
            firsttexel = 0;
        }
        if(lastsubmit) seconds += double(started - lastsubmit)/SDL_GetPerformanceFrequency();
        lastsubmit = started;
        skybakewaiting("");
    }

    bool skybakeoutput()
    {
        if(bakestate != COMPLETE || written || failedsave) return false;
        const LightmapLayout &layout = lightmaplayout();
        bool success = output.file || beginsave(layout);
        if(success && output.page < layout.pages.size()) success = savepage(layout);
        if(success && output.page < layout.pages.size()) return true;
        if(success)
        {
            success = output.file->flush();
            output.file.reset();
            if(success)
            {
#ifdef WIN32
                success = MoveFileExA(output.source, output.destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
                success = rename(output.source, output.destination) == 0;
#endif
            }
        }
        output.close(!success);
        written = success;
        failedsave = !success;
        if(success) conoutf("Saved Sky Lighting atlas to %s.", output.path);
        else conoutf(CON_ERROR, "Could not save Sky Lighting atlas to %s. Use saveskybake to retry.", output.path);
        return false;
    }
}
