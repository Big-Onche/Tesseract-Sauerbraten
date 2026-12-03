#include "../../engine/engine.h"
#include "particles.h"
#include <cmath>
#include <cstdlib>

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        struct MapDefinition
        {
            DefinitionKind kind;
            std::string name, body;
        };

        // Materials, emitters and legacy mappings commit as a single registry.
        static Definitions definitions, globaldefinitions;
        static std::vector<MapDefinition> mapdefinitions, pendingmap;
        static bool definitionsloaded = false, texturesretained = false, loadingmap = false, invalidmap = false;

        static Definitions mapcandidate;
        static const int MAX_MAP_DEFINITIONS = 256, MAX_DEFINITION_LENGTH = 16384;

        detail::Definitions::Definitions()
        {
            loopi(PART_LENS_FLARE + 1) legacy[i] = -1;
        }

        const Definitions &detail::currentdefinitions()
        {
            return definitions;
        }

        const Definitions &detail::emitterdefinitions()
        {
            return loadingmap ? mapcandidate : definitions;
        }

        bool detail::inmapdefinitions()
        {
            return loadingmap;
        }

        bool detail::ensurematerialtextures()
        {
            if(texturesretained) return true;
            if(!retaintextures(definitions)) return false;
            texturesretained = true;
            return true;
        }

        void detail::releasedefinitiontextures()
        {
            releasetextures(definitions);
            texturesretained = false;
        }

        template<class Definition, size_t N>
        static int definitionslot(const Definition (&entries)[N], const char *name)
        {
            int index = finddefinition(entries, name);
            if(index >= 0) return index;
            loopi(int(N)) if(!entries[i].name[0]) return i;
            return -1;
        }

        struct DefinitionReader
        {
            enum Token { END, WORD, LINE, OPEN, CLOSE, INVALID };
            const char *p;

            Token next(std::string &word)
            {
                word.clear();
                for(;;)
                {
                    p += strspn(p, " \t\r");
                    if(p[0] != '/' || p[1] != '/') break;
                    p += strcspn(p, "\n");
                }
                switch(*p)
                {
                    case '\0': return END;
                    case '\n': case ';': ++p; return LINE;
                    case '[': ++p; return OPEN;
                    case ']': ++p; return CLOSE;
                    case '(': case ')': return INVALID;
                    case '"':
                        ++p;
                        while(*p && *p != '"' && *p != '\n')
                        {
                            char c = *p++;
                            if(c == '^' && *p && *p != '\n')
                            {
                                c = *p++;
                                if(c == 'n') c = '\n';
                                else if(c == 't') c = '\t';
                                else if(c == 'f') c = '\f';
                            }
                            word += c;
                            if(word.size() >= MAXSTRLEN) return INVALID;
                        }
                        if(*p != '"') return INVALID;
                        ++p;
                        return WORD;
                    default:
                    {
                        size_t n = strcspn(p, " \t\r\n;[]()\"");
                        if(n >= MAXSTRLEN) return INVALID;
                        word.assign(p, n);
                        p += n;
                        return WORD;
                    }
                }
            }

            Token nextstatement(std::string &word)
            {
                Token t;
                do t = next(word); while(t == LINE);
                return t;
            }
        };

        static bool validname(const char *name)
        {
            return name[0] && strlen(name) < 64 &&
                strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(name);
        }

        bool detail::number(const std::string &arg, float &out, float lo, float hi)
        {
            char *end = NULL;
            float f = std::strtof(arg.c_str(), &end);
            if(end == arg.c_str() || *end || !std::isfinite(f) || f < lo || f > hi) return false;
            out = f;
            return true;
        }

        bool detail::numbers(const Arguments &args, float *out, int count, float lo, float hi)
        {
            if(int(args.size()) != count) return false;
            loopi(count) if(!number(args[i], out[i], lo, hi)) return false;
            return true;
        }

        bool detail::integer(const std::string &arg, uint32_t &out, uint32_t lo, uint32_t hi)
        {
            if(arg.empty() || arg.find_first_not_of("0123456789") != std::string::npos) return false;
            unsigned long long value = std::strtoull(arg.c_str(), NULL, 10);
            if(value < lo || value > hi) return false;
            out = uint32_t(value);
            return true;
        }

        bool detail::namedvalue(const Arguments &args, uint32_t &out, std::initializer_list<const char *> names)
        {
            if(args.size() != 1) return false;
            uint32_t i = 0;
            for(const char *name : names)
            {
                if(args[0] == name) { out = i; return true; }
                ++i;
            }
            return false;
        }

        bool detail::range(const Arguments &args, float (&out)[2], float lo, float hi)
        {
            return numbers(args, out, 2, lo, hi) && out[0] <= out[1];
        }

        static bool applydefinition(Definitions &registry, const MapDefinition &definition)
        {
            const char *name = definition.name.c_str();
            if(!validname(name))
            {
                conoutf(CON_ERROR, "[GPU Particles] Invalid definition name '%s'", name);
                return false;
            }

            if(definition.kind == LEGACY_MAPPING) return setlegacymapping(registry, name, definition.body.c_str());

            bool ismaterial = definition.kind == MATERIAL;
            int slot = ismaterial ? definitionslot(registry.materials, name) : definitionslot(registry.emitters, name);
            if(slot < 0)
            {
                conoutf(CON_ERROR, "[GPU Particles] Definition registry full while loading '%s'", name);
                return false;
            }

            MaterialDefinition material;
            EmitterDefinition emitter;
            material.gpu.softdistance = 8;
            GPUEmitter &e = emitter.gpu;
            e.direction[2] = e.coneheight = e.opacity = 1;
            loopi(3) e.color[i] = 1;
            loopi(2) e.lifetime[i] = e.size[i] = 1;
            uint32_t collision = 2;
            e.mass = 1;
            e.turbulencescale = 0.1f;
            e.turbulencespeed = 0.5f;
            e.restitution = 0.5f;
            e.friction = 0.3f;
            e.sleepvelocity = 0.1f;
            e.sleepdelay = 0.2f;
            e.physics = 2;
            e.collisionmode = COLLISION_UNSET;
            e.maxbounces = 65535;
            e.maxcollisionsperstep = 3;
            e.continuouscollision = 1;
            e.trailmaterial = UINT32_MAX;
            e.trailsegments = 8;
            e.traillifetime = 0.065f;
            e.trailwidth = 0.035f;
            e.tracerwidth = 0.2f;
            e.tracerlength = 36.0f;
            e.trailchance = e.tracerchance = 1;
            e.trailinterval = 0.008f;
            e.traildistance = 0.02f;
            for(int i = 0; i < CURVE_SAMPLES; ++i)
            {
                float fade = 1.0f - float(i)/(CURVE_SAMPLES - 1);
                e.trailcurve[i] = { { 1, 1, 1 }, fade, fade, fade, {} };
            }
            for(CurveSample &sample : e.curve) sample = { { 1, 1, 1 }, 1, 1, 1, 1, 0, 1, 1, 1, 1, -1, 1, {} };

            DefinitionReader reader{ definition.body.c_str() };
            std::string key, value;
            for(;;)
            {
                DefinitionReader::Token token = reader.nextstatement(key);
                if(token == DefinitionReader::END) break;
                Arguments args;
                if(token == DefinitionReader::WORD)
                {
                    while((token = reader.next(value)) == DefinitionReader::WORD && args.size() < 128) args.push_back(value);
                    if((token == DefinitionReader::LINE || token == DefinitionReader::END) &&
                       (ismaterial ? materialproperty(material, key, args) : emitterproperty(emitter, registry, collision, key, args))) continue;
                }
                conoutf(CON_ERROR, "[GPU Particles] Invalid property '%s' in '%s'", key.c_str(), name);
                return false;
            }

            if(ismaterial)
            {
                if(!material.texture[0])
                {
                    conoutf(CON_ERROR, "[GPU Particles] Material '%s' requires a texture", name);
                    return false;
                }
                if(material.gpu.distortion && material.gpu.distortionmode == DISTORT_NORMAL && !material.normalmap[0])
                {
                    conoutf(CON_ERROR, "[GPU Particles] Normal refraction material '%s' requires a normal map", name);
                    return false;
                }
                if(material.gpu.distortionmode == DISTORT_RADIAL && material.gpu.distortioninner > material.gpu.distortionouter)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Distortion inner radius exceeds outer radius in '%s'", name);
                    return false;
                }
                if(!material.gpu.padding[0]) material.gpu.softdistance = 0;
                material.gpu.padding[0] = 0;
                copystring(material.name, name);
                registry.materials[slot] = material;
            }
            else
            {
                if(e.collisionmode == COLLISION_UNSET) e.collisionmode = collision == 1 ? COLLISION_WORLD : COLLISION_OFF;
                if(!collision) e.collisionmode = COLLISION_OFF;
                if(e.physics == 2)
                    e.physics = e.collisionmode != COLLISION_OFF || e.drag > 0 || e.angulardrag > 0 || e.buoyancy > 0 || e.windinfluence > 0 ||
                                e.turbulence > 0 || e.terminalvelocity > 0 || e.maxvelocity > 0 || e.gravityinfluence > 0 ||
                                e.externalforce[0] != 0 || e.externalforce[1] != 0 || e.externalforce[2] != 0;
                if(emitter.material < 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires a material", name);
                    return false;
                }
                if((e.shape == SHAPE_SPHERE || e.shape == SHAPE_CONE) && e.radius <= 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires a positive radius", name);
                    return false;
                }
                if(e.shape == SHAPE_BOX && max(e.extents[0], max(e.extents[1], e.extents[2])) <= 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires positive box extents", name);
                    return false;
                }
                integratecurvedistance(e);
                copystring(emitter.name, name);
                registry.emitters[slot] = emitter;
            }
            return true;
        }

        static bool readdefinitions(Definitions &registry, const char *filename)
        {
            size_t length = 0;
            char *source = loadfile(filename, &length);
            if(!source || length > 256*1024 || memchr(source, '\0', length))
            {
                DELETEA(source);
                conoutf(CON_ERROR, "[GPU Particles] Cannot read definitions in %s", filename);
                return false;
            }

            DefinitionReader reader{ source };
            std::string command, ignored;
            bool valid = true;
            for(;;)
            {
                DefinitionReader::Token token = reader.nextstatement(command);
                if(token == DefinitionReader::END) break;
                MapDefinition entry;
                if(command == "particlematerial") entry.kind = MATERIAL;
                else if(command == "particleemitter") entry.kind = EMITTER;
                else if(command == "particlelegacy") entry.kind = LEGACY_MAPPING;
                else { valid = false; break; }
                if(reader.next(entry.name) != DefinitionReader::WORD) { valid = false; break; }

                if(entry.kind == LEGACY_MAPPING)
                {
                    if(reader.next(entry.body) != DefinitionReader::WORD) { valid = false; break; }
                }
                else
                {
                    if(reader.next(ignored) != DefinitionReader::OPEN) { valid = false; break; }
                    const char *start = reader.p;
                    do token = reader.next(ignored); while(token == DefinitionReader::LINE || token == DefinitionReader::WORD);
                    if(token != DefinitionReader::CLOSE) { valid = false; break; }
                    entry.body.assign(start, reader.p-1);
                }
                token = reader.next(ignored);
                if((token != DefinitionReader::LINE && token != DefinitionReader::END) || !applydefinition(registry, entry))
                {
                    valid = false;
                    break;
                }
            }
            DELETEA(source);
            if(!valid) conoutf(CON_ERROR, "[GPU Particles] Invalid definition in %s near '%s'", filename, command.c_str());
            return valid;
        }

        static bool compatible(const Definitions &candidate)
        {
            loopi(MAX_MATERIALS)
            {
                const MaterialDefinition &old = definitions.materials[i], &next = candidate.materials[i];
                if(old.name[0] && (strcmp(old.name, next.name) || strcmp(old.texture, next.texture) ||
                                   memcmp(&old.gpu, &next.gpu, offsetof(GPUMaterial, lighting)))) return false;
            }
            loopi(MAX_EMITTERS)
            {
                const EmitterDefinition &old = definitions.emitters[i], &next = candidate.emitters[i];
                if(!old.name[0]) continue;
                if(strcmp(old.name, next.name) || old.material != next.material ||
                   memcmp(&old.gpu, &next.gpu, offsetof(GPUEmitter, curve))) return false;
                loopj(CURVE_SAMPLES) if(memcmp(&old.gpu.curve[j], &next.gpu.curve[j], offsetof(CurveSample, density))) return false;
            }
            return !memcmp(definitions.legacy, candidate.legacy, sizeof(candidate.legacy));
        }

        static bool commitdefinitions(Definitions &candidate)
        {
            if(shadersloaded() && !retaintextures(candidate)) return false;
            if(initialized())
            {
                bool gpuChanged = false;
                loopi(MAX_MATERIALS) if(memcmp(&definitions.materials[i].gpu, &candidate.materials[i].gpu, sizeof(GPUMaterial))) gpuChanged = true;
                loopi(MAX_EMITTERS) if(memcmp(&definitions.emitters[i].gpu, &candidate.emitters[i].gpu, sizeof(GPUEmitter))) gpuChanged = true;
                if(gpuChanged && !uploaddefinitions(candidate))
                {
                    releasetextures(candidate);
                    return false;
                }
                if(!compatible(candidate))
                {
                    reset();
                    if(!initialized())
                    {
                        releasetextures(candidate);
                        initialize();
                        return false;
                    }
                }
            }
            remapinstances(candidate);
            releasetextures(definitions);
            definitions = candidate;
            if(profileisolationactive) refreshprofileisolation();
            profiledefinitionschanged();
            invalidateshadowmasks();
            texturesretained = shadersloaded();
            return true;
        }

        static bool reloaddefinitions()
        {
            Definitions base;
            if(!readdefinitions(base, "sauerract/config/particles/materials.cfg") ||
               !readdefinitions(base, "sauerract/config/particles/emitters.cfg") ||
               !readdefinitions(base, "sauerract/config/particles/legacy.cfg")) return false;
            if(!validatelegacymappings(base)) return false;
            Definitions candidate = base;
            for(const MapDefinition &entry : mapdefinitions) if(!applydefinition(candidate, entry)) return false;
            if(!commitdefinitions(candidate)) return false;
            globaldefinitions = base;
            definitionsloaded = true;
            return true;
        }

        bool detail::ensuredefinitions()
        {
            return definitionsloaded || reloaddefinitions();
        }

        void beginmapdefinitions()
        {
            mapcandidate = globaldefinitions;
            pendingmap.clear();
            beginmapinstances();
            invalidmap = false;
            loadingmap = true;
        }

        void endmapdefinitions()
        {
            if(!loadingmap) return;
            loadingmap = false;
            if(!invalidmap && commitdefinitions(mapcandidate)) mapdefinitions.swap(pendingmap);
            else rollbackmapinstances();
            pendingmap.clear();
        }

        void resetmapdefinitions()
        {
            resetmapinstances();
            mapdefinitions.clear();
            pendingmap.clear();
            loadingmap = false;
            reset();
            if(!definitionsloaded) return;
            Definitions candidate = globaldefinitions;
            if(commitdefinitions(candidate)) return;
            releasebackend();
            releasedefinitiontextures();
            definitions = globaldefinitions;
            if(profileisolationactive) refreshprofileisolation();
            if(gpuparticles) initialize();
        }

        void detail::registerdefinition(DefinitionKind kind, const char *name, const char *body)
        {
            if(!validname(name))
            {
                conoutf(CON_ERROR, "[GPU Particles] Invalid definition name '%s'", name);
                if(loadingmap) invalidmap = true;
                return;
            }
            if(strlen(body) > MAX_DEFINITION_LENGTH)
            {
                conoutf(CON_ERROR, "[GPU Particles] Definition '%s' is too long", name);
                if(loadingmap) invalidmap = true;
                return;
            }
            MapDefinition entry{ kind, name, body };
            if(loadingmap)
            {
                if(pendingmap.size() >= MAX_MAP_DEFINITIONS)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Map definition limit reached");
                    invalidmap = true;
                }
                else if(applydefinition(mapcandidate, entry)) pendingmap.push_back(entry);
                else invalidmap = true;
                return;
            }

            if(identflags & IDF_OVERRIDDEN)
            {
                if(mapdefinitions.size() >= MAX_MAP_DEFINITIONS)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Map definition limit reached");
                    return;
                }
                Definitions candidate = definitions;
                if(applydefinition(candidate, entry) && commitdefinitions(candidate)) mapdefinitions.push_back(entry);
                return;
            }

            Definitions base = globaldefinitions;
            if(!applydefinition(base, entry)) return;
            Definitions candidate = base;
            for(const MapDefinition &mapentry : mapdefinitions) if(!applydefinition(candidate, mapentry)) return;
            if(commitdefinitions(candidate)) globaldefinitions = base;
        }

        void detail::reloaddefinitionscommand()
        {
            if(loadingmap || (identflags & IDF_OVERRIDDEN))
                conoutf(CON_ERROR, "[GPU Particles] Reload is unavailable inside map scripts");
            else if(reloaddefinitions()) conoutf(CON_INIT, "[GPU Particles] Reloaded definitions");
            else conoutf(CON_ERROR, "[GPU Particles] Kept the previous definitions");
        }
    }
}
