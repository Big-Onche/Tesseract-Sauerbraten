#include "../../engine/engine.h"
#include "../renderer.h"
#include "internal.h"

#include <algorithm>

namespace renderer
{
    namespace raytracing
    {
        enum TextureRole { DIFFUSE, NORMAL, GLOW, COVERAGE, DETAIL_DIFFUSE, DETAIL_NORMAL, DECAL, SPECULAR, TEXTURE_ROLES };
        enum MaterialFlags { MODEL = 1, TRIPLANAR = 2, PACKED_SPECULAR = 4, ALPHA_RED = 8, DETAIL = 16, DECAL_ALPHA = 32, ALPHA_RGB = 64 };

        struct Material
        {
            uint maps[TEXTURE_ROLES] = {};
            vec4 colorcutoff = vec4(1, 1, 1, -1), glow = vec4(1, 1, 1, 0), pulse = vec4(0, 0, 0, 0);
            vec4 legacy = vec4(1, 0, 1, 1), uvs = vec4(1, 0, 0, 0), uvt = vec4(0, 1, 0, 0);
            vec4 triscale = vec4(1, 1, 1, 1), tribias = vec4(0.3f, 0.3f, 0.3f, 0);
            uint info[4] = {}; // ID, material flags, authored analytic-emitter proxy, reserved.
        };

        static_assert(sizeof(Material) == 176, "Ray tracing material layout must match std430");

        struct MaterialBatch
        {
            uint first, end, count;
            GLuint textures[MATERIAL_TEXTURE_UNITS];
        };

        static std::vector<MaterialSource> surfaces;
        struct MaterialBuffer
        {
            GLuint name = 0;
            std::vector<Material> uploaded;
        };

        using TextureHandle = std::array<uint, 2>;
        static_assert(sizeof(TextureHandle) == 8, "Bindless handle layout must match std430 uvec2");
        typedef uint64_t (APIENTRYP GetTextureHandle)(GLuint);
        typedef void (APIENTRYP SetTextureResidency)(uint64_t);
        static std::vector<Material> reflectionrecords, reflectionstaging;
        static std::vector<MaterialBatch> batches, reflectionbatches;
        static MaterialBatch coveragebatch;
        static MaterialBuffer materials, reflectionmaterials, coveragematerials, bindlessmaterials;
        static std::vector<TextureHandle> uploadedhandles;
        static std::map<GLuint, uint64_t> residenthandles;
        static GLuint handlebuffer;
        static uint materialrevision, materialcontentrevision;
        // The second entry applies to authored alpha geometry, where each side can be fully invisible.
        static std::vector<std::array<uint, 2>> intersectionflags, intersectionstaging;
        static bool intersectionflagsvalid = true;
        static int retrybindless;
        static bool animatedmaterials;
        static bool bindlesstablevalid, coveragetablevalid, coverageoverflow, reflectionbatchesvalid;
        static GetTextureHandle gethandle;
        static SetTextureResidency makeresident, makenonresident;
        static GLint64EXT materiallimit;
        static bool checkedlimits;

        static Texture *slottexture(const Slot &slot, int type)
        {
            int index = slot.findtextype(1 << type);
            return index >= 0 ? slot.sts[index].t : NULL;
        }

        static int authoredstage(const Slot &slot, int type)
        {
            loopv(slot.sts) if(slot.sts[i].type == type) return i;
            return -1;
        }

        static GLuint textureid(const Texture *texture)
        {
            return texture && texture != notexture && !(texture->type & Texture::STUB) && (texture->type & Texture::TYPE) == Texture::IMAGE
                ? texture->id : 0;
        }

        static void assignmap(Material &material, int role, const Texture *texture)
        {
            material.maps[role] = textureid(texture);
        }

        static const float *parameter(VSlot &vslot, const char *name)
        {
            const char *key = getshaderparamname(name, false);
            return key ? findslotparam(vslot, key) : NULL;
        }

        static vec2 projectionscale(const VSlot &vslot, const Texture *diffuse)
        {
            if(!diffuse) diffuse = notexture;
            const float scale = TEX_SCALE/max(vslot.scale, 1e-6f);
            return vec2(scale/max(diffuse ? diffuse->xs : 1, 1), scale/max(diffuse ? diffuse->ys : 1, 1));
        }

        static void worldmaterial(uint surface, Material &material)
        {
            VSlot &vslot = lookupvslot(surface);
            Slot &slot = *vslot.slot;
            Texture *diffuse = slottexture(slot, TEX_DIFFUSE), *normal = slottexture(slot, TEX_NORMAL);
            assignmap(material, DIFFUSE, diffuse);
            assignmap(material, NORMAL, normal);
            assignmap(material, GLOW, slottexture(slot, TEX_GLOW));
            material.colorcutoff = vec4(vslot.colorscale, -1);
            material.legacy.z = vslot.alphafront;
            material.legacy.w = vslot.alphaback;
            if(const float *gloss = parameter(vslot, "gloss")) material.legacy.x = gloss[0];
            if(const float *spec = parameter(vslot, "specscale")) material.legacy.y = spec[0];
            if(const float *glow = parameter(vslot, "glowcolor")) material.glow = vec4(vec(glow), 0);
            if(const float *pulse = parameter(vslot, "pulseglowcolor")) material.pulse = vec4(vec(pulse), 0);
            if(const float *speed = parameter(vslot, "pulseglowspeed")) material.pulse.w = speed[0];
            if(const float *proxy = parameter(vslot, "giemissiveproxy")) material.info[2] = proxy[0] > 0;
            if(const float *bias = parameter(vslot, "triplanarbias")) material.tribias = vec4(vec(bias), 0);

            int alpha = authoredstage(slot, TEX_ALPHA), spec = authoredstage(slot, TEX_SPEC);
            if(alpha >= 0)
            {
                const Slot::Tex &mask = slot.sts[alpha];
                if(slot.sts.inrange(mask.combined))
                {
                    Texture *packed = slot.sts[mask.combined].t;
                    if(packed && (packed->type & Texture::ALPHA)) assignmap(material, COVERAGE, packed);
                }
                else
                {
                    assignmap(material, COVERAGE, mask.t);
                    if(mask.t && mask.t->bpp < 3) material.info[1] |= ALPHA_RED;
                    else if(mask.t && !(mask.t->type & Texture::ALPHA)) material.info[1] |= ALPHA_RGB;
                }
                // World alpha maps represent coverage. Fully uncovered texels can be skipped.
                if(material.maps[COVERAGE]) material.colorcutoff.w = 0;
            }
            if(spec >= 0)
            {
                if(slot.sts.inrange(slot.sts[spec].combined) && slot.sts[slot.sts[spec].combined].type == TEX_DIFFUSE)
                    material.info[1] |= PACKED_SPECULAR;
                else assignmap(material, SPECULAR, slot.sts[spec].t);
            }

            vec2 s, t;
            texrotationmatrix(vslot.rotation, s, t);
            vec2 offset = texrotationoffset(vslot, s, t), scale = projectionscale(vslot, diffuse);
            const Texture *size = diffuse ? diffuse : notexture;
            const vec4 scroll = texscrolltransform(vslot, s, t);
            material.uvs = vec4(vec2(s).mul(scale.x*scroll.z), -offset.x*scroll.z/max(size ? size->xs : 1, 1), scroll.x);
            material.uvt = vec4(vec2(t).mul(scale.y*scroll.w), -offset.y*scroll.w/max(size ? size->ys : 1, 1), scroll.y);
            material.triscale = vec4(scale.x, scale.y, scale.x, scale.y);
            if(slot.shader && (slot.shader->type & SHADER_TRIPLANAR))
            {
                material.info[1] |= TRIPLANAR;
                if(vslot.detail && slot.shader->name && strstr(slot.shader->name, "detail"))
                {
                    VSlot &detail = lookupvslot(vslot.detail);
                    Texture *detaildiffuse = slottexture(*detail.slot, TEX_DIFFUSE);
                    assignmap(material, DETAIL_DIFFUSE, detaildiffuse);
                    assignmap(material, DETAIL_NORMAL, slottexture(*detail.slot, TEX_NORMAL));
                    vec2 detailscale = projectionscale(detail, detaildiffuse);
                    material.triscale.z = detailscale.x;
                    material.triscale.w = detailscale.y;
                    material.info[1] |= DETAIL;
                }
            }
        }

        static void modelmaterial(const MaterialSource &source, Material &material)
        {
            material.info[1] |= MODEL;
            model *m = source.name.empty() ? NULL : loadmodel(source.name.c_str());
            const BIH *bih = m ? m->bih : NULL;
            if(!bih || source.mesh >= bih->nummeshes) return;
            const BIH::mesh &mesh = bih->meshes[source.mesh];
            if(!mesh.readsurface)
            {
                assignmap(material, DIFFUSE, mesh.tex);
                return;
            }

            BIH::surface skin = mesh.readsurface(mesh.skin);
            assignmap(material, DIFFUSE, skin.diffuse);
            assignmap(material, NORMAL, skin.normal);
            assignmap(material, GLOW, skin.masks);
            assignmap(material, DECAL, skin.decal);
            if(skin.decal && (skin.decal->type & Texture::ALPHA)) material.info[1] |= DECAL_ALPHA;
            if(skin.cutoff > 0)
            {
                assignmap(material, COVERAGE, skin.diffuse);
                if(material.maps[COVERAGE]) material.colorcutoff.w = skin.cutoff;
            }
            material.colorcutoff = vec4(skin.color, material.colorcutoff.w);
            material.glow = vec4(skin.glow, skin.glowdelta, skin.fullbright, 0);
            material.pulse.w = skin.glowpulse;
            material.legacy = vec4(skin.gloss, skin.spec, 1, 1);
            material.uvs.w = skin.scroll.x;
            material.uvt.w = skin.scroll.y;
        }

        static bool materialsupported()
        {
            if(!supported() || !glUniform2ui_ || !glGetIntegeri_v_ || !glGetInteger64i_v_) return false;
            if(!checkedlimits)
            {
                GLint bindings = 0, blocks = 0, units = 0;
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
                glGetIntegerv(GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS, &units);
                if(bindings >= MATERIAL_BINDING_COUNT && blocks >= BUFFER_COUNT + 1 && units >= MATERIAL_TEXTURE_UNITS)
                    glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &materiallimit);
                checkedlimits = true;
            }
            return materiallimit > 0;
        }

        void setsurfacematerials(const std::vector<MaterialSource> &sources)
        {
            surfaces = sources;
            ++materialrevision;
        }

        unsigned int materialgeneration()
        {
            return materialrevision;
        }

        const std::vector<std::array<uint, 2>> &materialintersectionflags()
        {
            return intersectionflags;
        }

        static std::array<uint, 2> classifyintersection(const Material &material)
        {
            const uint flags = RT_FLAGS_KNOWN | (material.colorcutoff.w < 0.0f ? 0u : RT_CUTOUT);
            const uint invisible = (material.legacy.z <= 0.0f ? RT_SKIP_FRONT : 0u) | (material.legacy.w <= 0.0f ? RT_SKIP_BACK : 0u);
            return { flags, flags | invisible };
        }

        static void readmaterial(const MaterialSource &source, uint index, Material &material)
        {
            material.info[0] = source.mesh < 0 ? source.surface : 0x80000000u | index;
            if(source.mesh < 0) worldmaterial(source.surface, material);
            else modelmaterial(source, material);
        }

        size_t stageintersectionflags(const std::vector<MaterialSource> &sources)
        {
            const size_t count = intersectionflags.size();
            if(sources.size() <= count) return count;
            intersectionflags.reserve(sources.size());
            for(uint i = uint(count); i < sources.size(); ++i)
            {
                Material material;
                readmaterial(sources[i], i, material);
                intersectionflags.push_back(classifyintersection(material));
            }
            return count;
        }

        void discardstagedintersectionflags(size_t count)
        {
            intersectionflags.resize(count);
        }

        static void syncintersectionflags(const std::vector<Material> &records)
        {
            intersectionstaging.clear();
            intersectionstaging.reserve(records.size());
            for(const Material &material : records) intersectionstaging.push_back(classifyintersection(material));
            if(intersectionstaging != intersectionflags)
            {
                intersectionflags.swap(intersectionstaging);
                intersectionflagsvalid = false;
                ++materialrevision;
            }
            if(!intersectionflagsvalid) intersectionflagsvalid = refreshintersectionflags();
        }

        static void releasebuffer(MaterialBuffer &storage)
        {
            if(storage.name) glDeleteBuffers_(1, &storage.name);
            storage = {};
        }

        static void releasebindlessmaterials()
        {
            if(!residenthandles.empty())
            {
                // Texture residency must outlive queued dispatches that reference these handles.
                glFinish();
                for(const auto &entry : residenthandles) makenonresident(entry.second);
                residenthandles.clear();
            }
            if(handlebuffer) glDeleteBuffers_(1, &handlebuffer);
            handlebuffer = 0;
            uploadedhandles.clear();
            releasebuffer(bindlessmaterials);
            retrybindless = 0;
            bindlesstablevalid = false;
        }

        void forgetmaterialtexture(unsigned int texture)
        {
            ++materialrevision;
            auto entry = residenthandles.find(texture);
            if(entry != residenthandles.end())
            {
                glFinish();
                makenonresident(entry->second);
                residenthandles.erase(entry);
                bindlesstablevalid = false;
            }
            retrybindless = 0;
        }

        void releasereflectionmaterials()
        {
            releasebindlessmaterials();
            releasebuffer(reflectionmaterials);
            releasebuffer(coveragematerials);
            std::vector<Material>().swap(reflectionrecords);
            animatedmaterials = false;
            std::vector<Material>().swap(reflectionstaging);
            std::vector<MaterialBatch>().swap(reflectionbatches);
            coveragetablevalid = coverageoverflow = reflectionbatchesvalid = false;
            gethandle = NULL;
            makeresident = NULL;
            makenonresident = NULL;
        }

        void releasematerials()
        {
            releasebuffer(materials);
            std::vector<MaterialSource>().swap(surfaces);
            std::vector<MaterialBatch>().swap(batches);
            std::vector<std::array<uint, 2>>().swap(intersectionflags);
            std::vector<std::array<uint, 2>>().swap(intersectionstaging);
            intersectionflagsvalid = true;
            materiallimit = 0;
            checkedlimits = false;
        }

        static constexpr uint reflectionmaps = (1u << DIFFUSE) | (1u << GLOW) | (1u << COVERAGE) | (1u << DETAIL_DIFFUSE) | (1u << DECAL);

        static bool readmaterials(std::vector<Material> &records, bool resident = false)
        {
            if(!(resident ? ready() : prepare()) || surfaces.empty() || !materialsupported() || surfaces.size() > size_t(materiallimit)/sizeof(Material)) return false;
            records.clear();
            records.reserve(surfaces.size());
            for(uint i = 0; i < surfaces.size(); ++i) readmaterial(surfaces[i], i, records.emplace_back());
            syncintersectionflags(records);
            return true;
        }

        static bool uploadtable(GLuint &buffer, const void *data, size_t size)
        {
            GLint previous = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            if(!buffer) glGenBuffers_(1, &buffer);
            if(!buffer) return false;
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(size), data, GL_DYNAMIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
            return glGetError() == GL_NO_ERROR;
        }

        static bool uploadmaterials(MaterialBuffer &storage, std::vector<Material> &records)
        {
            const size_t size = records.size()*sizeof(Material);
            if(storage.name && records.size() == storage.uploaded.size() && !memcmp(records.data(), storage.uploaded.data(), size)) return true;
            if(!uploadtable(storage.name, records.data(), size))
            {
                storage.uploaded.clear();
                return false;
            }
            storage.uploaded.swap(records);
            return true;
        }

        static bool resolveunits(Material &material, MaterialBatch &batch, uint texturemask)
        {
            uint count = batch.count, units[TEXTURE_ROLES] = {};
            for(uint i = 0; i < TEXTURE_ROLES; ++i)
            {
                const GLuint texture = (texturemask & (1u << i)) ? material.maps[i] : 0;
                if(!texture) continue;
                GLuint *slot = std::find(batch.textures, batch.textures + count, texture);
                if(slot == batch.textures + count)
                {
                    if(count == MATERIAL_TEXTURE_UNITS) return false;
                    *slot = texture;
                    ++count;
                }
                units[i] = uint(slot - batch.textures) + 1;
            }
            batch.count = count;
            memcpy(material.maps, units, sizeof(units));
            return true;
        }

        static uint preparebatches(std::vector<Material> &records, uint texturemask, MaterialBuffer &storage, std::vector<MaterialBatch> &entries)
        {
            entries.clear();
            entries.push_back({});
            for(uint i = 0; i < records.size(); ++i)
            {
                if(!resolveunits(records[i], entries.back(), texturemask))
                {
                    entries.push_back({ i, i, 0, {} });
                    if(!resolveunits(records[i], entries.back(), texturemask)) return 0;
                }
                entries.back().end = i + 1;
            }
            return uploadmaterials(storage, records) ? uint(entries.size()) : 0;
        }

        unsigned int preparematerials(MaterialTextures textures)
        {
            std::vector<Material> records;
            if(!readmaterials(records)) return 0;
            return preparebatches(records, textures == REFLECTION_MATERIAL_TEXTURES ? reflectionmaps : (1u << TEXTURE_ROLES) - 1,
                                  materials, batches);
        }

        bool preparereflectionmaterials(bool resident)
        {
            if(!readmaterials(reflectionstaging, resident)) return false;
            if(reflectionstaging.size() == reflectionrecords.size() &&
               !memcmp(reflectionstaging.data(), reflectionrecords.data(), reflectionrecords.size()*sizeof(Material))) return true;
            reflectionrecords.swap(reflectionstaging);
            ++materialcontentrevision;
            animatedmaterials = std::any_of(reflectionrecords.begin(), reflectionrecords.end(), [](const Material &material)
            {
                return material.uvs.w != 0 || material.uvt.w != 0 || material.pulse.w != 0;
            });
            ++materialrevision;
            bindlesstablevalid = coveragetablevalid = coverageoverflow = reflectionbatchesvalid = false;
            retrybindless = 0;
            return true;
        }

        bool materialemissioncandidate(uint index)
        {
            if(index >= reflectionrecords.size()) return false;
            const Material &m = reflectionrecords[index];
            if(m.info[2]) return false;
            if(m.info[1] & MODEL)
                return m.glow.z > 0 || (m.maps[GLOW] && (m.glow.x > 0 || (m.pulse.w > 0 && m.glow.x + m.glow.y > 0)));
            const bool glow = max(m.glow.x, max(m.glow.y, m.glow.z)) > 0;
            const bool pulse = m.pulse.w != 0 && max(m.pulse.x, max(m.pulse.y, m.pulse.z)) > 0;
            return m.maps[GLOW] && (glow || pulse);
        }

        unsigned int tracedmaterialcontentgeneration()
        {
            return materialcontentrevision;
        }

        uint64_t staticmaterialsignature(bool occlusiononly)
        {
            static uint geometry = ~0u, material = ~0u;
            static uint64_t occlusion, transport;
            static std::vector<uint> used;
            const uint revision = staticgeneration();
            if(geometry != revision)
            {
                const Update *scene = publishedgeometry();
                if(!scene || !scene->staticworld) return 0;
                const Scene &world = scene->staticworld->geometry;
                const auto &words = world.layouts[world.layout].words;
                std::vector<bool> seen(reflectionrecords.size(), false);
                used.clear();
                if(words.size() >= 4 && words[3] < words.size())
                {
                    const uint *shading = words.data() + words[3];
                    for(uint i = 0; i < shading[0]; ++i)
                    {
                        const uint index = shading[5 + 4*i] >> 3;
                        if(index >= seen.size() || seen[index]) continue;
                        seen[index] = true;
                        used.push_back(index);
                    }
                }
                geometry = revision;
                material = ~0u;
            }
            if(material == materialcontentrevision) return occlusiononly ? occlusion : transport;
            material = materialcontentrevision;
            occlusion = transport = 14695981039346656037ull;
            const auto append = [](uint64_t &signature, const void *bytes, size_t count)
            {
                const uchar *data = static_cast<const uchar *>(bytes);
                loopi(count) signature = (signature ^ data[i])*1099511628211ull;
            };
            for(uint index : used)
            {
                if(index >= reflectionrecords.size()) continue;
                const Material &record = reflectionrecords[index];
                append(transport, &record, sizeof(record));
                const auto flags = classifyintersection(record);
                append(occlusion, flags.data(), sizeof(flags));
                if(record.colorcutoff.w < 0.0f) continue;
                append(occlusion, &record.colorcutoff.w, sizeof(float));
                append(occlusion, &record.maps[COVERAGE], sizeof(uint));
                const uint coverageflags = record.info[1] & (MODEL | TRIPLANAR | ALPHA_RED | ALPHA_RGB);
                append(occlusion, &coverageflags, sizeof(uint));
                if(coverageflags & TRIPLANAR)
                {
                    append(occlusion, &record.triscale, sizeof(vec4));
                    append(occlusion, record.tribias.v, 3*sizeof(float));
                }
                else if(!(coverageflags & MODEL))
                {
                    append(occlusion, record.uvs.v, 3*sizeof(float));
                    append(occlusion, record.uvt.v, 3*sizeof(float));
                }
            }
            return occlusiononly ? occlusion : transport;
        }

        bool animatedtracedmaterials()
        {
            return animatedmaterials;
        }

        bool preparecoveragematerials()
        {
            if(coveragetablevalid || coverageoverflow) return coveragetablevalid;
            coveragebatch = {};
            auto records = reflectionrecords;
            for(Material &material : records)
            {
                // Only cutouts need texture access during traversal.
                if(material.colorcutoff.w < 0.0f) material.maps[COVERAGE] = 0;
                if(!resolveunits(material, coveragebatch, 1u << COVERAGE))
                {
                    coverageoverflow = true;
                    return false;
                }
            }
            return coveragetablevalid = uploadmaterials(coveragematerials, records);
        }

        unsigned int preparereflectionbatches()
        {
            if(reflectionbatchesvalid) return uint(reflectionbatches.size());
            auto records = reflectionrecords;
            const uint count = preparebatches(records, reflectionmaps, reflectionmaterials, reflectionbatches);
            reflectionbatchesvalid = count != 0;
            return count;
        }

        bool preparebindlessmaterials()
        {
            if(bindlesstablevalid) return true;
            if(totalmillis < retrybindless) return false;
            if(!gethandle || !makeresident || !makenonresident)
            {
                gethandle = reinterpret_cast<GetTextureHandle>(SDL_GL_GetProcAddress("glGetTextureHandleARB"));
                makeresident = reinterpret_cast<SetTextureResidency>(SDL_GL_GetProcAddress("glMakeTextureHandleResidentARB"));
                makenonresident = reinterpret_cast<SetTextureResidency>(SDL_GL_GetProcAddress("glMakeTextureHandleNonResidentARB"));
                if(!gethandle || !makeresident || !makenonresident)
                {
                    retrybindless = totalmillis + 1000;
                    return false;
                }
            }

            auto records = reflectionrecords;
            std::map<GLuint, uint> indices;
            std::vector<TextureHandle> handles(1);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
            {
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
            for(Material &material : records) for(uint role = 0; role < TEXTURE_ROLES; ++role)
            {
                uint &texture = material.maps[role];
                if(!(reflectionmaps & (1u << role))) texture = 0;
                if(!texture) continue;
                const auto added = indices.emplace(texture, uint(handles.size()));
                if(added.second)
                {
                    const auto cached = residenthandles.find(texture);
                    uint64_t handle;
                    if(cached != residenthandles.end()) handle = cached->second;
                    else
                    {
                        handle = gethandle(texture);
                        if(handle) makeresident(handle);
                        const GLenum error = glGetError();
                        if(!handle || error != GL_NO_ERROR)
                        {
                            releasebindlessmaterials();
                            retrybindless = totalmillis + 1000;
                            return false;
                        }
                        residenthandles.emplace(texture, handle);
                    }
                    handles.push_back({ uint(handle), uint(handle >> 32) });
                }
                texture = added.first->second;
            }

            if(handles.size() > size_t(materiallimit)/sizeof(TextureHandle) ||
               ((handles != uploadedhandles || !handlebuffer) && !uploadtable(handlebuffer, handles.data(), handles.size()*sizeof(TextureHandle))) ||
               !uploadmaterials(bindlessmaterials, records))
            {
                releasebindlessmaterials();
                retrybindless = totalmillis + 1000;
                return false;
            }
            uploadedhandles.swap(handles);
            if(residenthandles.size() > indices.size())
            {
                glFinish();
                for(auto entry = residenthandles.begin(); entry != residenthandles.end();)
                {
                    if(indices.count(entry->first)) ++entry;
                    else
                    {
                        makenonresident(entry->second);
                        entry = residenthandles.erase(entry);
                    }
                }
            }
            return bindlesstablevalid = true;
        }

        static void bindtextures(const MaterialBatch &entry, GLenum restoreunit, uint firstunit = 0)
        {
            for(uint i = 0; i < entry.count; ++i)
            {
                glActiveTexture_(GL_TEXTURE0 + firstunit + i);
                if(glBindSampler_) glBindSampler_(firstunit + i, 0);
                glBindTexture(GL_TEXTURE_2D, entry.textures[i]);
            }
            glActiveTexture_(restoreunit);
        }

        void bindmaterialstate(int time, int scale, int ignoreflags)
        {
            glUniform1f_(time, float(lastmillis));
            glUniform2f_(scale, pbrroughnessscale, pbrspecularscale);
            glUniform1i_(ignoreflags, !intersectionflagsvalid);
        }

        void bindmaterialbatch(unsigned int program, unsigned int batch)
        {
            ASSERT(batch < batches.size());
            const MaterialBatch &entry = batches[batch];
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, materials.name);
            glUniform2ui_(glGetUniformLocation_(program, "rtMaterialRange"), entry.first, entry.end);
            bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                              glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
            GLint active = GL_TEXTURE0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            bindtextures(entry, GLenum(active));
        }

        void bindreflectionmaterials()
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, reflectionmaterials.name);
        }

        void bindreflectionbatch(int range, unsigned int batch)
        {
            ASSERT(batch < reflectionbatches.size());
            const MaterialBatch &entry = reflectionbatches[batch];
            glUniform2ui_(range, entry.first, entry.end);
            bindtextures(entry, GL_TEXTURE0);
        }

        void bindcoveragematerials()
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, coveragematerials.name);
            bindtextures(coveragebatch, GL_TEXTURE0);
        }

        int preparevisibilitycoverage()
        {
            return preparereflectionmaterials() && preparecoveragematerials() ? int(coveragebatch.count) : -1;
        }

        void bindvisibilitycoverage(unsigned int program, unsigned int firstunit)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, coveragematerials.name);
            bindtextures(coveragebatch, GL_TEXTURE0, firstunit);
            bindmaterialstate(glGetUniformLocation_(program, "rtTime"), glGetUniformLocation_(program, "rtLegacyScale"),
                              glGetUniformLocation_(program, "rtIgnoreIntersectionFlags"));
        }

        void bindbindlessmaterials()
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, MATERIAL_BINDING, bindlessmaterials.name);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, REFLECTION_HANDLE_BINDING, handlebuffer);
        }

        unsigned long long materialbytes()
        {
            return (materials.uploaded.size() + reflectionmaterials.uploaded.size() + coveragematerials.uploaded.size() +
                    bindlessmaterials.uploaded.size())*sizeof(Material) + uploadedhandles.size()*sizeof(TextureHandle);
        }
    }
}
