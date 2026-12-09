#include "lightmapinternal.h"
#include "../gi/gi.h"
#include "../lighting.h"
#include "../../raytracing/internal.h"
#include "../../renderer.h"

#include <array>
#include <memory>

namespace renderer::lighting::baking
{
    VAR(skybakesamples, 1, 256, 16777216);
    VAR(skybakebatchsize, 1, 4096, 16384);
    VAR(skybakesamplesperpass, 1, 1, 16);
    VAR(skybakeadaptive, 0, 0, 1);
    VAR(skybakedebug, 0, 0, 8);

    VARP(gibakesamples, 1, 1024, 16777216);
    VARP(gibakebounces, 1, 8, 32);
    VARP(gibakebatchsize, 1, 1024, 16384);
    VARP(gibakesamplesperpass, 1, 1, 16);
    VARP(gibakerussianroulette, 0, 1, 1);
    VARP(gibakeenvironmentimportance, 0, 1, 1);
    VARP(gibakeemissiveimportance, 0, 1, 1);
    VARP(gibakeadaptive, 0, 0, 1);
    VARP(gibakeadaptiveminsamples, 1, 64, 16777216);
    FVARP(gibakeadaptiveabsolute, 0, 0.0001f, 16);
    FVARP(gibakeadaptivethreshold, 0, 0.02f, 1);
    VARP(gibakeadaptiveresample, 0, 16, 1024);
    VARP(gibakestats, 0, 0, 1);
    VAR(gibakedebug, 0, 0, 11);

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
            Pixel work, paths;
        };
        struct BatchTexel
        {
            Receiver receiver;
            Moments moments;
        };
        static_assert(sizeof(Receiver) == 80 && sizeof(Moments) == 64 && sizeof(BatchTexel) == 144 && sizeof(Pixel) == 16);

        struct Placement
        {
            std::vector<uint> charts, paddingends;
            GLuint pixels = 0;
            size_t pixelcount = 0;
        };
        struct Page
        {
            GLuint history = 0, stats = 0;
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
        struct Bake
        {
            const BakeSignal signal;
            Run bakestate = IDLE;
            BakeEnvironment previous = {};
            bool haveenvironment = false;
            const char *waiting = "";
            uint currentpage = 0, firsttexel = 0, submittedpages = 0, samplesfloor = 0, sweep = 0;
            int sweepsamples = 0, target = 0, adaptive = -1;
            int minSamples = 0, resample = 0;
            float absolute = 0, relative = 0;
            bool probe = false;
            GLuint pending = 0;
            GLsync fence = nullptr;
            double seconds = 0;
            Uint64 lastsubmit = 0;
            std::vector<Page> pages;

            bool indirect() const
            {
                return signal == INDIRECT_BAKE;
            }

            const char *name() const
            {
                return indirect() ? "GI bake" : "Sky bake";
            }

            int sampletarget() const
            {
                return indirect() ? gibakesamples : skybakesamples;
            }

            bool adapt() const
            {
                return indirect() ? gibakeadaptive : skybakeadaptive;
            }

            profiling::Pass pass(profiling::Pass skyPass) const
            {
                return indirect() ? profiling::Pass(profiling::GIBAKE_RECEIVERS + (skyPass - profiling::SKYBAKE_RECEIVERS)) : skyPass;
            }

            void endpoll();
            void resetpages();
            void stop(Run state);
            void start();
            bool environment(const BakeEnvironment &key);
            void wait(const char *reason);
            void status() const;
            void batch(Shader &trace);
        };
        Bake sky = { SKY_BAKE }, gi = { INDIRECT_BAKE };

        Bake &bake(BakeSignal signal)
        {
            return signal == INDIRECT_BAKE ? gi : sky;
        }

        bool written, failedprogram, failedsave;
        GLuint batchbuffer, updateprogram, tracefbo, dummy;
        uint programticket, scratchcount;
        std::vector<Placement> placements;
        std::vector<BatchTexel> receivers;
        PFNGLFENCESYNCPROC fencesync;
        PFNGLCLIENTWAITSYNCPROC pollsync;
        PFNGLDELETESYNCPROC deletesync;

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

        void Bake::endpoll()
        {
            if(fence) deletesync(fence);
            if(pending) glDeleteBuffers_(1, &pending);
            fence = nullptr;
            pending = 0;
        }

        void Bake::resetpages()
        {
            endpoll();
            if(!indirect())
            {
                output.close(true);
                written = failedsave = false;
            }
            for(uint i = 0; i < pages.size(); ++i)
            {
                const Page &page = pages[i];
                if(page.stats)
                {
                    glDeleteTextures(1, &page.stats);
                    GLuint &texture = lightmapbaketexture(signal, i);
                    glDeleteTextures(1, &texture);
                    texture = 0;
                }
                if(page.history) glDeleteBuffers_(1, &page.history);
            }
            pages.clear();
            currentpage = firsttexel = submittedpages = samplesfloor = sweep = 0;
            sweepsamples = target = 0;
            adaptive = -1;
            probe = false;
            seconds = 0;
            lastsubmit = 0;
        }

        void Bake::stop(Run state)
        {
            bakestate = state;
            lastsubmit = 0;
            raytracing::require(raytracing::SKY_BAKE, sky.bakestate == RUNNING || gi.bakestate == RUNNING);
        }

        void Bake::start()
        {
            if(mainmenu || !worldroot || !*game::getclientmap())
            {
                conoutf("Load or save a named map before baking.");
                return;
            }
            if(!physical() && !getvar("lighting"))
            {
                conoutf("Set lighting 1 before baking.");
                return;
            }
            if(!getvar("lightmaps")) setvar("lightmaps", 1);
            if(indirect() && bakestate == COMPLETE && adapt()) probe = true;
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
                programticket = queuecomputeprogram("Lightmap bake atlas and accumulation", sources, 2);
            }
            if(!pollcomputeprogram(programticket, updateprogram)) return false;
            failedprogram = !updateprogram;
            return updateprogram != 0;
        }

        bool prepareplacement(const LightmapPage &atlas, const LightmapLayout &layout, Placement &page)
        {
            if(page.pixels) return true;
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if((atlas.valid + atlas.padding)*sizeof(Pixel) > size_t(limit)) return false;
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

            if(!upload(page.pixels, pixels.size()*sizeof(Pixel), pixels.data(), GL_STATIC_DRAW)) return false;
            page.pixelcount = pixels.size();
            return true;
        }

        bool preparepage(BakeSignal signal, uint index, const LightmapLayout &layout, Page &page)
        {
            if(page.history) return true;
            const LightmapPage &atlas = layout.pages[index];
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if(atlas.valid*sizeof(Moments) > size_t(limit)) return false;
            const std::vector<uint> zero(max(atlas.valid*sizeof(Moments)/4, size_t(layout.size)*layout.size*4), 0);
            if(!upload(page.history, atlas.valid*sizeof(Moments), zero.data(), GL_DYNAMIC_COPY)) return false;
            GLuint &texture = lightmapbaketexture(signal, index);
            const GLuint baked = createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, zero.data(), true);
            page.stats = createlightmaptexture(layout.size, GL_RGBA32F, GL_FLOAT, zero.data(), false);
            if(!baked || !page.stats)
            {
                if(baked) glDeleteTextures(1, &baked);
                if(page.stats) glDeleteTextures(1, &page.stats);
                glDeleteBuffers_(1, &page.history);
                page.history = page.stats = 0;
                return false;
            }
            if(texture) glDeleteTextures(1, &texture);
            texture = baked;
            return true;
        }

        void reconstruct(const LightmapLayout &layout, const Placement &page, uint first, uint count)
        {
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
                        receivers.push_back({ { vec4(receiver.position, 0), vec4(receiver.positionerror, 0), vec4(receiver.geometric, 0),
                                              vec4(receiver.shading, 0), { uint(texelid), id, 0, 0 } }, {} });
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
            const GLuint sky = bakedtexture(SKY_BAKE, output.page);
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

        void Bake::status() const
        {
            const LightmapLayout &layout = lightmaplayout();
            uint64_t processed = 0, finished = 0, samples = 0, bytes = 0;
            std::array<uint64_t, 4> work = {}, paths = {};
            if(submittedpages)
            {
                GLint buffer;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &buffer);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                std::vector<Moments> history;
                for(uint i = 0; i < pages.size(); ++i)
                {
                    const Page &page = pages[i];
                    if(!page.history) continue;
                    history.resize(layout.pages[i].valid);
                    glBindBuffer_(GL_COPY_READ_BUFFER, page.history);
                    glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, history.size()*sizeof(Moments), history.data());
                    bytes += history.size()*sizeof(Moments) + size_t(layout.size)*layout.size*24;
                    for(const Moments &texel : history)
                    {
                        const uint count = uint(texel.mean.w);
                        processed += count > 0;
                        finished += count >= uint(sampletarget()) || (adapt() && texel.variance.w > 0);
                        samples += count;
                        loopj(4)
                        {
                            work[j] += texel.work[j];
                            paths[j] += texel.paths[j];
                        }
                    }
                }
                glBindBuffer_(GL_COPY_READ_BUFFER, buffer);
            }
            uint64_t shared = size_t(scratchcount)*sizeof(BatchTexel) + (dummy ? size_t(tracewidth)*tracewidth*4 : 0);
            shared += ::renderer::lighting::gi::lightmapbakeproposalbytes();
            for(const Placement &page : placements) shared += page.pixelcount*sizeof(Pixel);
            if(pending) bytes += 2*sizeof(uint);
            if(!indirect() && output.buffer) bytes += size_t(layout.size)*layout.size*8;

            const size_t valid = layout.texels.size();
            const char *states[] = { "idle", "running", "paused", "cancelled", "complete" };
            conoutf("%s %s: %llu/%llu initialized, %llu pending, %llu converged or capped (%.2f%%), %u/%u pages touched", name(),
                    states[bakestate], (unsigned long long)processed, (unsigned long long)valid, (unsigned long long)(valid - finished),
                    (unsigned long long)finished, valid ? 100.0*finished/valid : 0, submittedpages, uint(layout.pages.size()));
            conoutf("%llu samples, %.2f per texel, %llu invalid samples, %.0f samples/s, %llu GPU payload bytes (+%llu shared)",
                    (unsigned long long)samples, valid ? double(samples)/valid : 0, (unsigned long long)work[1],
                    seconds > 0 ? samples/seconds : 0, (unsigned long long)bytes, (unsigned long long)shared);
            if(indirect())
                conoutf("%llu instrumented samples: %llu generated paths, %llu ClosestHit, %llu AnyHit, %.2f mean hits/path, %llu roulette exits",
                        (unsigned long long)paths[2], (unsigned long long)work[3], (unsigned long long)work[2], (unsigned long long)work[0],
                        work[3] ? double(paths[0])/work[3] : 0, (unsigned long long)paths[1]);
            else conoutf("%llu AnyHit queries", (unsigned long long)work[0]);
            if(*waiting) conoutf("%s %s.", name(), waiting);
        }

        void releaseplacement()
        {
            for(const Placement &page : placements)
                if(page.pixels) glDeleteBuffers_(1, &page.pixels);
            placements.clear();
        }

        void releasescratch()
        {
            if(programticket) cancelcomputeprogram(programticket);
            if(updateprogram) glDeleteProgram_(updateprogram);
            if(tracefbo) glDeleteFramebuffers_(1, &tracefbo);
            if(dummy) glDeleteTextures(1, &dummy);
            if(batchbuffer) glDeleteBuffers_(1, &batchbuffer);
            programticket = updateprogram = tracefbo = dummy = batchbuffer = scratchcount = 0;
            failedprogram = false;
            std::vector<BatchTexel>().swap(receivers);
        }

        void clear(Bake &job)
        {
            job.resetpages();
            job.haveenvironment = false;
            job.waiting = "";
            job.stop(IDLE);
            if(sky.bakestate == IDLE && gi.bakestate == IDLE)
            {
                releaseplacement();
                releasescratch();
            }
        }

        void inspectgitexel(int page, int x, int y)
        {
            const LightmapLayout &layout = lightmaplayout();
            if(page >= 0 && size_t(page) < gi.pages.size() && gi.pages[page].history && x >= 0 && y >= 0 && x < layout.size && y < layout.size)
            {
                size_t index = 0;
                for(uint id : placements[page].charts)
                {
                    const LightmapChart &chart = layout.charts[id];
                    for(size_t i = 0; i < chart.texels; ++i, ++index)
                    {
                        const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                        if(chart.atlas.x + texel.x != x || chart.atlas.y + texel.y != y) continue;
                        Moments history;
                        GLint previous;
                        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                        glBindBuffer_(GL_COPY_READ_BUFFER, gi.pages[page].history);
                        glGetBufferSubData_(GL_COPY_READ_BUFFER, index*sizeof(Moments), sizeof(history), &history);
                        glBindBuffer_(GL_COPY_READ_BUFFER, previous);
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[chart.triangle], chart.triangle, texel.weights);
                        const float count = history.mean.w;
                        const float variance = count > 1 ? max(history.variance.x, 0.0f)/(count - 1) : 0;
                        conoutf("GI %d/%d/%d: E/pi (%.8g %.8g %.8g), %u samples, variance %.8g, standard error %.8g, adaptive %d",
                                page, x, y, history.mean.x, history.mean.y, history.mean.z, uint(count), variance,
                                sqrtf(variance/max(count, 1.0f)), history.variance.w > 0);
                        conoutf("Position %.8g %.8g %.8g, geometric normal %.6g %.6g %.6g, shading normal %.6g %.6g %.6g",
                                receiver.position.x, receiver.position.y, receiver.position.z,
                                receiver.geometric.x, receiver.geometric.y, receiver.geometric.z,
                                receiver.shading.x, receiver.shading.y, receiver.shading.z);
                        return;
                    }
                }
            }
            conoutf("No allocated GI receiver at atlas page %d, texel (%d, %d).", page, x, y);
        }

        ICOMMAND(skybakestatus, "", (), sky.status());
        ICOMMAND(bakesky, "", (), sky.start());
        ICOMMAND(resumeskybake, "", (), sky.start());
        ICOMMAND(pauseskybake, "", (), { if(sky.bakestate == RUNNING) sky.stop(PAUSED); });
        ICOMMAND(cancelskybake, "", (), { if(sky.bakestate == RUNNING || sky.bakestate == PAUSED) sky.stop(CANCELLED); });
        ICOMMAND(clearskybake, "", (), clear(sky));
        ICOMMAND(saveskybake, "", (),
        {
            if(sky.bakestate == COMPLETE) written = failedsave = false;
            else conoutf("Finish the sky bake before saving its atlas.");
        });
        ICOMMAND(gibakestatus, "", (), gi.status());
        ICOMMAND(gibaketexel, "iii", (int *page, int *x, int *y), inspectgitexel(*page, *x, *y));
        ICOMMAND(bakegi, "", (), gi.start());
        ICOMMAND(resumegibake, "", (), gi.start());
        ICOMMAND(pausegibake, "", (), { if(gi.bakestate == RUNNING) gi.stop(PAUSED); });
        ICOMMAND(cancelgibake, "", (), { if(gi.bakestate == RUNNING || gi.bakestate == PAUSED) gi.stop(CANCELLED); });
        ICOMMAND(cleargibake, "", (), clear(gi));

        void Bake::wait(const char *reason)
        {
            if(!strcmp(waiting, reason)) return;
            waiting = reason;
            if(*waiting) conoutf("%s %s.", name(), waiting);
        }

        bool Bake::environment(const BakeEnvironment &key)
        {
            if(haveenvironment && previous.key() != key.key())
            {
                resetpages();
                if(bakestate == COMPLETE) stop(CANCELLED);
                wait("discarded samples after a change to the bake inputs");
            }
            previous = key;
            haveenvironment = true;
            if(bakestate != RUNNING) return false;

            const int minimum = indirect() ? gibakeadaptiveminsamples : 64;
            const float abs = indirect() ? gibakeadaptiveabsolute : 0.0001f, rel = indirect() ? gibakeadaptivethreshold : 0.05f;
            const int period = indirect() ? gibakeadaptiveresample : 0;
            const bool convergencechange = adaptive != adapt() || minSamples != minimum || absolute != abs || relative != rel;
            if(target != sampletarget() || convergencechange || resample != period)
            {
                endpoll();
                if(!indirect())
                {
                    output.close(true);
                    written = failedsave = false;
                }
                if(!adapt() && adaptive > 0) samplesfloor = 0;
                currentpage = firsttexel = sweep = 0;
                target = sampletarget();
                adaptive = adapt();
                minSamples = minimum;
                absolute = abs;
                relative = rel;
                resample = period;
                sweepsamples = 0;
                probe |= indirect() && convergencechange;
            }
            if(!indirect() && samplesfloor >= uint(target))
            {
                stop(COMPLETE);
                conoutf("Sky bake complete. Saving HDR atlas.");
                return false;
            }
            return true;
        }

        void Bake::batch(Shader &trace)
        {
            const LightmapLayout &layout = lightmaplayout();
            if(!layout.size) return;
            if(layout.texels.empty())
            {
                wait("found no lightmap receivers");
                stop(CANCELLED);
                return;
            }
            if(!prepareupdates())
            {
                wait(failedprogram ? "could not compile the atlas update program" : "is preparing the atlas update program");
                if(failedprogram) stop(PAUSED);
                return;
            }
            if(placements.empty())
            {
                placements.resize(layout.pages.size());
                for(uint i = 0; i < layout.charts.size(); ++i)
                    if(layout.charts[i].texels) placements[layout.charts[i].page].charts.push_back(i);
            }
            if(pages.empty()) pages.resize(layout.pages.size());
            while(currentpage < pages.size() && placements[currentpage].charts.empty()) ++currentpage;

            const bool tally = indirect();
            if(currentpage == pages.size())
            {
                if(tally)
                {
                    if(!fence)
                    {
                        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                        fence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                        if(fence) return;
                        wait("could not create the completion fence");
                        stop(PAUSED);
                        return;
                    }
                    const GLenum fenceState = pollsync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                    if(fenceState == GL_TIMEOUT_EXPIRED) return;
                    if(fenceState == GL_WAIT_FAILED)
                    {
                        wait("could not poll GPU convergence");
                        endpoll();
                        currentpage = firsttexel = 0;
                        stop(PAUSED);
                        return;
                    }
                    GLint previous;
                    uint remaining = 0, invalid = 0;
                    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                    glBindBuffer_(GL_COPY_READ_BUFFER, pending);
                    const uint *result = static_cast<const uint *>(glMapBufferRange_(GL_COPY_READ_BUFFER, 0, 2*sizeof(uint), GL_MAP_READ_BIT));
                    if(result)
                    {
                        remaining = result[0];
                        invalid = result[1];
                    }
                    const bool read = result && glUnmapBuffer_(GL_COPY_READ_BUFFER) != GL_FALSE;
                    glBindBuffer_(GL_COPY_READ_BUFFER, previous);
                    endpoll();
                    currentpage = firsttexel = 0;
                    if(!read || invalid)
                    {
                        wait(read ? "paused after a non-finite path sample; see gibakestatus" : "could not read GPU convergence");
                        stop(PAUSED);
                        return;
                    }
                    if(!remaining)
                    {
                        probe = false;
                        stop(COMPLETE);
                        conoutf("GI bake complete.");
                        return;
                    }
                }
                else samplesfloor += sweepsamples;
                currentpage = 0;
                sweepsamples = 0;
                ++sweep;
                probe = false;
                return;
            }

            const Uint64 started = SDL_GetPerformanceCounter();
            const BatchBindings bindings;
            const BufferBinding history(2), batch(3), pixels(4), completion(5);
            Page &page = pages[currentpage];
            Placement &placement = placements[currentpage];
            const uint valid = uint(layout.pages[currentpage].valid);
            const uint count = min(uint(indirect() ? gibakebatchsize : skybakebatchsize), valid - firsttexel);
            if(!sweepsamples)
            {
                const int perpass = indirect() ? gibakesamplesperpass : skybakesamplesperpass;
                sweepsamples = tally ? perpass : min(perpass, target - int(samplesfloor));
            }
            if(tally && !pending)
            {
                fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
                pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
                deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
                const uint zero[2] = {};
                if(!fencesync || !pollsync || !deletesync || !glMapBufferRange_ || !glUnmapBuffer_ ||
                   !upload(pending, sizeof(zero), zero, GL_DYNAMIC_COPY))
                {
                    wait("could not allocate asynchronous convergence tracking");
                    stop(PAUSED);
                    return;
                }
            }
            {
                LightmapProfile timer(pass(profiling::SKYBAKE_RECEIVERS));
                if(!prepareplacement(layout.pages[currentpage], layout, placement) ||
                   !preparepage(signal, currentpage, layout, page) || !preparetracefbo())
                {
                    wait("could not allocate GPU resources for this page");
                    stop(PAUSED);
                    return;
                }
                reconstruct(layout, placement, firsttexel, count);
            }
            if(!upload(batchbuffer, count*sizeof(BatchTexel), receivers.data(), GL_STREAM_DRAW))
            {
                scratchcount = 0;
                wait("could not allocate the GPU batch buffer");
                stop(PAUSED);
                return;
            }
            scratchcount = count;
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, page.history);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, batchbuffer);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placement.pixels);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, tally ? pending : batchbuffer);
            glUseProgram_(updateprogram);
            glUniform4i_(glGetUniformLocation_(updateprogram, "skyBakeBatch"), firsttexel, count, sweepsamples, target);
            dispatch(3, 0, count, pass(profiling::SKYBAKE_ACCUMULATE));
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
            glViewport(0, 0, tracewidth, (count + tracewidth - 1)/tracewidth);
            // The raw compute bind does not change Shader's cached fragment program.
            glUseProgram_(trace.program);
            trace.set();
            LOCALPARAMI(skyBakeBatch, firsttexel, count, sweepsamples, target);
            LOCALPARAMI(skyBakeAdaptive, adaptive);
            LOCALPARAMI(giBakeProbe, sweep, resample, probe);
            {
                profiling::Scope timer(pass(profiling::SKYBAKE_TRACE));
                screenquad();
            }
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram_(updateprogram);
            glUniform1i_(glGetUniformLocation_(updateprogram, "skyBakeAdaptive"), adaptive);
            glUniform1i_(glGetUniformLocation_(updateprogram, "giBakeTally"), tally);
            glUniform3f_(glGetUniformLocation_(updateprogram, "skyBakeThresholds"), minSamples, absolute, relative);
            dispatch(0, 0, count, pass(profiling::SKYBAKE_ACCUMULATE));
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            if(adaptive || tally)
            {
                dispatch(1, 0, count, pass(profiling::SKYBAKE_ADAPTIVE));
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            }
            glBindImageTexture_(0, bakedtexture(signal, currentpage), 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            glBindImageTexture_(1, page.stats, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
            dispatch(2, firsttexel, count, pass(profiling::SKYBAKE_ATLAS));
            dispatch(2, valid + placement.paddingends[firsttexel], placement.paddingends[firsttexel + count] - placement.paddingends[firsttexel],
                     pass(profiling::SKYBAKE_PADDING));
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
            wait("");
        }
    }

    void resetlightmapbakes(bool unload)
    {
        for(Bake *job : { &sky, &gi })
        {
            if(unload) clear(*job);
            else
            {
                job->resetpages();
                job->haveenvironment = false;
                if(job->bakestate == COMPLETE) job->stop(CANCELLED);
            }
        }
        releaseplacement();
    }

    bool lightmapbakewatching(BakeSignal signal)
    {
        return bake(signal).bakestate != IDLE;
    }

    bool lightmapbakerunning(BakeSignal signal)
    {
        return bake(signal).bakestate == RUNNING;
    }

    void lightmapbakewaiting(BakeSignal signal, const char *reason)
    {
        bake(signal).wait(reason);
    }

    GLuint bakedtexture(BakeSignal signal, uint page)
    {
        const auto &pages = bake(signal).pages;
        if(page >= pages.size() || !pages[page].stats) return 0;
        const LightmapPage &atlas = lightmaplayout().pages[page];
        return signal == INDIRECT_BAKE ? atlas.indirect : atlas.sky;
    }

    GLuint bakestatstexture(BakeSignal signal, uint page)
    {
        const auto &pages = bake(signal).pages;
        return page < pages.size() ? pages[page].stats : 0;
    }

    void lightmapbakebatch(BakeSignal signal, Shader &trace)
    {
        bake(signal).batch(trace);
    }

    static void skybakeoutput()
    {
        if(sky.bakestate != COMPLETE || written || failedsave) return;
        const LightmapLayout &layout = lightmaplayout();
        bool success = output.file || beginsave(layout);
        if(success && output.page < layout.pages.size()) success = savepage(layout);
        if(success && output.page < layout.pages.size()) return;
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
    }

    void renderlightmapbakes()
    {
        if(drawtex) return;
        const bool sky = lightmapbakewatching(SKY_BAKE), indirect = lightmapbakewatching(INDIRECT_BAKE);
        const bool running = lightmapbakerunning(SKY_BAKE) || lightmapbakerunning(INDIRECT_BAKE);
        if(!running) ::renderer::lighting::gi::releaselightmapbakeproposals();
        if(!sky && !indirect) return;

        const char *reason = nullptr;
        if(!physical()) reason = "waits for Physical lighting";
        else if(running && (glslversion < 430 || !hasCompute || !glGetBufferSubData_ || !glGetInteger64v_ || !glBindSampler_))
            reason = "requires OpenGL 4.3 GPU baking support";
        else if(running && (!raytracing::prepare() || raytracing::scenepending())) reason = "waits for the traced scene";
        else if(running && !raytracing::preparereflectionmaterials()) reason = "waits for the traced materials";
        if(reason)
        {
            if(sky) lightmapbakewaiting(SKY_BAKE, reason);
            if(indirect) lightmapbakewaiting(INDIRECT_BAKE, reason);
            return;
        }
        if(!running && raytracing::ready() && !raytracing::scenepending())
            raytracing::preparereflectionmaterials(true);

        const LightStorage storage = lightstorage();
        BakeEnvironment key;
        key.geometry = raytracing::staticgeneration();
        key.sky = skysourcerevision();
        key.atmosphere = skyatmosphererevision();
        key.rotation = bakeskyactive() ? getskyboxrotation() : 0;
        if(key.atmosphere) key.sun = getdirectionallightdir();
        if(sky)
        {
            key.materials = raytracing::staticmaterialsignature(true);
            if(bake(SKY_BAKE).environment(key)) ::renderer::lighting::gi::renderlightmapbaketrace(SKY_BAKE, key, storage);
            else skybakeoutput();
        }
        if(indirect)
        {
            key.materials = raytracing::staticmaterialsignature(false);
            uint dynamics;
            lightstoragerevisions(key.lights, dynamics);
            key.bounces = gibakebounces;
            key.roughness = pbrroughnessscale;
            key.specular = pbrspecularscale;
            key.intensity = gibakeskyintensity();
            if(bake(INDIRECT_BAKE).environment(key)) ::renderer::lighting::gi::renderlightmapbaketrace(INDIRECT_BAKE, key, storage);
        }
    }
}
