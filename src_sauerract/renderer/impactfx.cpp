#include "../engine/engine.h"
#include "../engine/particlerenderer.h"
#include "impactfx.h"
#include "particles/particles.h"

namespace renderer
{
    namespace impactfx
    {
        namespace
        {
            VARP(improvedbulletimpacts, 0, 0, 1);
            VARP(ibidistance, 128, 256, 4096);
            FVARP(ibishotgunstrength, 0.1f, 0.55f, 3.0f);
            FVARP(ibichaingunstrength, 0.1f, 1.0f, 3.0f);
            FVARP(ibipistolstrength, 0.1f, 0.8f, 3.0f);
            FVARP(ibiriflestrength, 0.1f, 1.5f, 3.0f);

            enum { IMPACT_SPARK, IMPACT_CHIP, IMPACT_SMOKE, IMPACT_DUST, IMPACT_PARTICLES, IMPACT_TINTED_SMOKE };

            struct bulletimpactmaterial
            {
                float amount[IMPACT_PARTICLES];
                float restitution, friction;
                int chipcolor, dustcolor;
            };

            const bulletimpactmaterial &getbulletimpactmaterial(const bulletimpactsurface &surface)
            {
                static const bulletimpactmaterial stone = { { 2, 4, 2.6f, 3.2f }, 0.36f, 0.38f, 0x928477, 0xA49788 },
                                                  metal = { { 10, 1, 2.5f, 0.3f }, 0.59f, 0.20f, 0xA6A9AD, 0x85858A },
                                                  wood  = { { 0.2f, 5, 1.2f, 3 }, 0.25f, 0.58f, 0x9C7046, 0xAC8A62 },
                                                  soil  = { { 0, 2, 0.2f, 5 }, 0.12f, 0.72f, 0x806749, 0x9B805E },
                                                  glass = { { 0.8f, 6, 0.4f, 1.4f }, 0.48f, 0.17f, 0xB1D3DA, 0xBDD2D4 },
                                                  ice   = { { 0, 3, 0.2f, 3.5f }, 0.32f, 0.10f, 0xB7D7E4, 0xD1DDE1 };
                if(isclipped(surface.material&MATF_VOLUME)) return glass;
                if(!surface.texture) return stone;

                // Maps lack physical surface tags for most textures. Infer a profile from the diffuse asset name.
                string name;
                copystring(name, surface.texture);
                for(char *c = name; *c; ++c) *c = tolower(uchar(*c));
                if(strstr(name, "glass")) return glass;
                if(strstr(name, "snow") || strstr(name, "/ice") || strstr(name, "_ice")) return ice;
                if(strstr(name, "wood") || strstr(name, "plank") || strstr(name, "bark")) return wood;
                if(strstr(name, "grass") || strstr(name, "dirt") || strstr(name, "sand") || strstr(name, "mud") ||
                   strstr(name, "soil") || strstr(name, "gravel")) return soil;
                if(strstr(name, "metal") || strstr(name, "steel") || strstr(name, "iron") || strstr(name, "copper") ||
                   strstr(name, "rust") || strstr(name, "alum")) return metal;
                return stone;
            }

            vec sparkcolor(float heat)
            {
                const vec hot(255, 224, 142), orange(255, 144, 45), red(122, 31, 9);
                heat = clamp(heat, 0.0f, 1.0f);
                return heat > 0.5f ? vec(orange).lerp(hot, 2*heat - 1) : vec(red).lerp(orange, 2*heat);
            }

            struct bulletimpactparticle
            {
                vec pos, velocity, tail;
                plane walls[2];
                float size, expansion, density, drag, phase, heat, sparkpath;
                int kind, born, updated, lifetime, rotation, bounces, color, sparkscale;
            };

            const int MAX_BULLET_IMPACT_PARTICLES = 768;
            const float BULLET_IMPACT_CLEARANCE = 0.025f;
            vector<bulletimpactparticle> bulletimpactparticles;

            float bulletimpactrandom()
            {
                static uint state = 0x57DCC9E5u;
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                return (state >> 8)*(1.0f/16777216.0f);
            }

            float bulletimpactrange(float low, float high)
            {
                return low + (high-low)*bulletimpactrandom();
            }

            FVAR(ibifragmentsize, 0.25f, 2.0f, 2.0f);
            VAR(ibifragmentlifetime, 250, 2000, 5000);
            VAR(ibifragmentmaxamount, 0, 5, 32);

            const float MAX_FRAGMENT_RADIUS = 0.60f;

            struct bulletfragmentmesh
            {
                int numvertices, numfaces;
                vec vertices[6];
                uchar faces[8][3];
            };

            const bulletfragmentmesh fragmentmeshes[] =
            {
                // Irregular chip.
                { 4, 4, { vec(-0.75f, -0.45f, -0.28f), vec(0.63f, -0.55f, -0.27f),
                          vec(0.20f, 0.68f, -0.34f), vec(-0.16f, 0.06f, 0.78f) },
                        { { 0, 2, 1 }, { 0, 1, 3 }, { 1, 2, 3 }, { 2, 0, 3 } } },
                // Flat triangular flake.
                { 6, 8, { vec(-0.72f, -0.52f, -0.16f), vec(0.82f, -0.27f, -0.14f), vec(-0.38f, 0.71f, -0.13f),
                          vec(-0.72f, -0.52f, 0.14f), vec(0.82f, -0.27f, 0.05f), vec(-0.38f, 0.71f, 0.23f) },
                        { { 0, 2, 1 }, { 3, 4, 5 }, { 0, 1, 4 }, { 0, 4, 3 }, { 1, 2, 5 }, { 1, 5, 4 }, { 2, 0, 3 }, { 2, 3, 5 } } },
                // Long, faceted splinter.
                { 6, 8, { vec(0.91f, 0.08f, -0.07f), vec(-0.11f, 0.39f, 0), vec(-0.87f, -0.06f, 0.06f),
                          vec(0.03f, -0.27f, 0), vec(-0.16f, 0.05f, 0.33f), vec(0.10f, -0.03f, -0.27f) },
                        { { 0, 1, 4 }, { 1, 2, 4 }, { 2, 3, 4 }, { 3, 0, 4 }, { 1, 0, 5 }, { 2, 1, 5 }, { 3, 2, 5 }, { 0, 3, 5 } } },
                // Chunk with a broad middle and blunt tips.
                { 6, 8, { vec(0.68f, 0.06f, -0.05f), vec(0.08f, 0.73f, 0.05f), vec(-0.73f, -0.03f, -0.10f),
                          vec(-0.10f, -0.60f, 0.07f), vec(0.21f, 0.13f, 0.64f), vec(-0.18f, -0.03f, -0.61f) },
                        { { 0, 1, 4 }, { 1, 2, 4 }, { 2, 3, 4 }, { 3, 0, 4 }, { 1, 0, 5 }, { 2, 1, 5 }, { 3, 2, 5 }, { 0, 3, 5 } } }
            };

            struct bulletimpacttexture
            {
                Texture *diffuse;
                vec2 uv, scale;
                bvec tint;

                bulletimpacttexture(const bulletimpactsurface &surface, const vec &contact, int color)
                    : diffuse(surface.model.texture), uv(surface.model.uv), scale(0, 0), tint(bvec::hexcolor(color))
                {
                    if(isclipped(surface.material&MATF_VOLUME))
                    {
                        // Volume glass has a refraction texture and a material tint, with no diffuse face.
                        diffuse = NULL;
                        tint = getglasscolour(surface.material&MATF_INDEX);
                    }
                    else if(surface.texslot >= 0)
                    {
                        const VSlot &vslot = lookupvslot(surface.texslot);
                        int index = vslot.slot->findtextype(1<<TEX_DIFFUSE);
                        if(index >= 0) diffuse = vslot.slot->sts[index].t;
                        if(diffuse && diffuse != notexture)
                        {
                            vec4 sgen, tgen;
                            calctexgen(vslot, dimension(surface.face), sgen, tgen);
                            uv = vec2(sgen.dot(contact), tgen.dot(contact));
                            scale = vec2(sgen.magnitude3(), tgen.magnitude3());
                            tint = bvec(uchar(clamp(vslot.colorscale.x, 0.0f, 1.0f)*255), uchar(clamp(vslot.colorscale.y, 0.0f, 1.0f)*255),
                                        uchar(clamp(vslot.colorscale.z, 0.0f, 1.0f)*255));
                        }
                    }
                    else if(diffuse && diffuse != notexture)
                    {
                        scale = vec2(TEX_SCALE/float(diffuse->xs), TEX_SCALE/float(diffuse->ys));
                        tint = bvec(255, 255, 255);
                    }
                    if(diffuse == notexture) diffuse = NULL;
                }
            };

            struct bulletfragment
            {
                vec pos, velocity, spin, ground, shape;
                quat orientation;
                bulletimpacttexture texture;
                const bulletimpactmaterial *material;
                const bulletfragmentmesh *mesh;
                float radius, rollingfriction;
                int updated, expires, fademillis;
                bool settled;

                bulletfragment(const bulletimpacttexture &texture, const bulletimpactmaterial &material, const vec &pos,
                               const vec &velocity, float radius)
                    : pos(pos), velocity(velocity), ground(0, 0, 0), texture(texture), material(&material), radius(radius),
                      rollingfriction(material.friction), updated(lastmillis), settled(false)
                {
                    int lifetime = int(bulletimpactrange(0.76f, 1.28f)*ibifragmentlifetime);
                    expires = lastmillis+lifetime;
                    fademillis = min(240, lifetime/4);
                    mesh = &fragmentmeshes[int(bulletimpactrange(0, sizeof(fragmentmeshes)/sizeof(fragmentmeshes[0])))];
                    shape = vec(bulletimpactrange(0.78f, 1), bulletimpactrange(0.72f, 1), bulletimpactrange(0.72f, 1));
                    vec axis(bulletimpactrange(-1, 1), bulletimpactrange(-1, 1), bulletimpactrange(-1, 1));
                    if(axis.iszero()) axis.z = 1;
                    axis.safenormalize();
                    orientation = quat(axis, bulletimpactrange(0, 2*M_PI)).normalize();
                    spin = axis.mul(bulletimpactrange(8, 32));
                }
            };

            vector<bulletfragment> bulletfragments;

            void fragmentvertices(const bulletfragment &fragment, vec (&vertices)[6])
            {
                loopi(fragment.mesh->numvertices)
                    vertices[i] = fragment.orientation.rotate(vec(fragment.mesh->vertices[i]).mul(fragment.shape)).mul(fragment.radius);
            }

            void settlefragment(bulletfragment &fragment)
            {
                vec vertices[6], best(0, 0, 0);
                fragmentvertices(fragment, vertices);
                float facing = 1;
                loopi(fragment.mesh->numfaces)
                {
                    const auto &face = fragment.mesh->faces[i];
                    vec normal = vec().cross(vertices[face[0]], vertices[face[1]], vertices[face[2]]).normalize();
                    float alignment = normal.dot(fragment.ground);
                    if(alignment >= facing) continue;
                    facing = alignment;
                    best = normal;
                }
                fragment.orientation = quat(best, vec(fragment.ground).neg()).mul(fragment.orientation).normalize();
                fragment.velocity = fragment.spin = vec(0, 0, 0);
                fragment.settled = true;
            }

            bool advancefragment(physent &body, const vec &motion, vec &normal)
            {
                if(motion.iszero()) return false;
                const vec start = body.o;
                int steps = max(1, int(ceilf(motion.magnitude()/(0.75f*body.radius))));
                vec safe = start;
                loopi(steps)
                {
                    body.o = vec(start).madd(motion, (i+1)/float(steps));
                    if(!collidebulletfragment(body, motion, normal))
                    {
                        safe = body.o;
                        continue;
                    }
                    vec blocked = body.o;
                    loopj(4)
                    {
                        vec candidate;
                        body.o.lerp(safe, blocked, 0.5f);
                        if(collidebulletfragment(body, motion, candidate))
                        {
                            blocked = body.o;
                            if(!candidate.iszero()) normal = candidate;
                        }
                        else safe = body.o;
                    }
                    body.o = safe;
                    normal.safenormalize();
                    return true;
                }
                return false;
            }

            bool movefragment(bulletfragment &fragment, float dt)
            {
                physent body;
                body.type = ENT_BOUNCE;
                body.o = fragment.pos;
                body.radius = body.xradius = body.yradius = body.eyeheight = body.aboveeye = fragment.radius;
                const vec gravity(0, 0, -GRAVITY);
                if(fragment.ground.iszero()) fragment.velocity.madd(gravity, dt).mul(expf(-0.8f*dt));
                else
                {
                    fragment.velocity.madd(fragment.ground, -fragment.velocity.dot(fragment.ground));
                    fragment.velocity.madd(vec(gravity).madd(fragment.ground, -gravity.dot(fragment.ground)), dt);
                    fragment.velocity.mul(expf(-(2.0f+6*fragment.rollingfriction)*dt));
                }

                vec normal;
                if(advancefragment(body, vec(fragment.velocity).mul(dt), normal))
                {
                    if(normal.iszero()) normal = vec(fragment.velocity).safenormalize().neg();
                    const vec toward = vec(normal).neg();
                    const float range = fragment.radius+0.12f;
                    bulletimpactsurface surface;
                    const bulletimpactmaterial &target = tracebulletimpact(body.o, toward, range, surface, false) < range ?
                                                         getbulletimpactmaterial(surface) : *fragment.material;
                    float friction = (fragment.material->friction+target.friction)*0.5f;
                    float restitution = sqrtf(fragment.material->restitution*target.restitution);
                    float inward = min(fragment.velocity.dot(normal), 0.0f);
                    fragment.velocity.madd(normal, -inward).mul(1-friction);
                    fragment.spin.mul(1-friction).madd(vec().cross(normal, fragment.velocity), friction/fragment.radius);
                    if(normal.z >= 0.55f && -inward*restitution < 3.5f)
                    {
                        fragment.ground = normal;
                        fragment.rollingfriction = friction;
                    }
                    else
                    {
                        fragment.velocity.madd(normal, -inward*restitution);
                        fragment.ground = vec(0, 0, 0);
                    }
                }

                if(!fragment.ground.iszero())
                {
                    const vec before = body.o;
                    if(advancefragment(body, vec(0, 0, -0.08f), normal) && normal.z >= 0.55f)
                    {
                        fragment.ground = normal;
                        const vec rolling = vec().cross(normal, fragment.velocity).div(fragment.radius);
                        fragment.spin.lerp(rolling, min(14*dt, 1.0f));
                        if(fragment.velocity.squaredlen() < 2.25f &&
                           1-normal.z*normal.z <= fragment.rollingfriction*fragment.rollingfriction*normal.z*normal.z)
                            settlefragment(fragment);
                    }
                    else
                    {
                        body.o = before;
                        fragment.ground = vec(0, 0, 0);
                    }
                }
                fragment.pos = body.o;
                float spin = fragment.spin.magnitude();
                if(spin > 1e-4f)
                    fragment.orientation = quat(vec(fragment.spin).div(spin), min(spin*dt, 1.2f)).mul(fragment.orientation).normalize();
                return insideworld(fragment.pos);
            }

            void updatebulletfragments()
            {
                for(int i = bulletfragments.length()-1; i >= 0; --i)
                {
                    bulletfragment &fragment = bulletfragments[i];
                    bool alive = lastmillis < fragment.expires;
                    while(alive && !fragment.settled && fragment.updated < lastmillis)
                    {
                        int step = min(lastmillis-fragment.updated, 12);
                        fragment.updated += step;
                        alive = movefragment(fragment, step*0.001f);
                    }
                    if(!alive) bulletfragments.removeunordered(i);
                }
            }

            struct bulletfragmentrenderer : partrenderer
            {
                int capacity = 0;

                bulletfragmentrenderer() : partrenderer("sauerract/texture/base/white.png", 0, PT_PART|PT_LERP|PT_SHADER) {}

                void init(int n) override
                {
                    capacity = min(n, 192);
                    if(bulletfragments.length() > capacity) bulletfragments.setsize(capacity);
                }
                void reset() override
                {
                    bulletfragments.setsize(0);
                }
                int count() override
                {
                    return bulletfragments.length();
                }
                bool haswork() override
                {
                    return !bulletfragments.empty();
                }
                particle *addpart(const vec &, const vec &, int, int, float, int) override
                {
                    return NULL;
                }

                void render() override
                {
                    Shader *shader = lookupshaderbyname("particledebris");
                    if(!shader) return;
                    shader->set();
                    LOCALPARAMF(colorscale, ldrscale, ldrscale, ldrscale, 1);
                    gle::defvertex();
                    gle::deftexcoord0();
                    gle::defcolor(4, GL_UNSIGNED_BYTE);

                    vector<const bulletfragment *> draworder;
                    loopv(bulletfragments) draworder.add(&bulletfragments[i]);
                    draworder.sort([](const bulletfragment *a, const bulletfragment *b)
                    {
                        uint ta = a->texture.diffuse ? a->texture.diffuse->id : 0, tb = b->texture.diffuse ? b->texture.diffuse->id : 0;
                        return ta < tb;
                    });

                    Texture *bound = NULL;
                    loopv(draworder)
                    {
                        const bulletfragment &p = *draworder[i];
                        Texture *diffuse = p.texture.diffuse ? p.texture.diffuse : tex;
                        if(diffuse != bound)
                        {
                            if(bound) gle::end();
                            glBindTexture(GL_TEXTURE_2D, diffuse->id);
                            gle::begin(GL_TRIANGLES);
                            bound = diffuse;
                        }

                        vec vertices[6], center = p.pos;
                        fragmentvertices(p, vertices);
                        if(!p.ground.iszero())
                        {
                            float bottom = 0;
                            loopj(p.mesh->numvertices) bottom = min(bottom, p.ground.dot(vertices[j]));
                            center.madd(p.ground, -(p.radius+bottom)+0.005f);
                        }
                        const uchar alpha = uchar(255*clamp((p.expires-lastmillis)/float(p.fademillis), 0.0f, 1.0f));
                        loopj(p.mesh->numfaces)
                        {
                            const auto &face = p.mesh->faces[j];
                            vec normal = vec().cross(vertices[face[0]], vertices[face[1]], vertices[face[2]]);
                            if(normal.dot(vec(camera1->o).sub(center).sub(vertices[face[0]])) <= 0) continue;
                            float shade = 0.68f + 0.32f*max(normal.normalize().z, 0.0f);
                            bvec tint(uchar(p.texture.tint.r*shade), uchar(p.texture.tint.g*shade), uchar(p.texture.tint.b*shade));
                            const vec tangent = vec(vertices[face[1]]).sub(vertices[face[0]]).normalize(), bitangent = vec().cross(normal, tangent);
                            const vec centroid = vec(vertices[face[0]]).add(vertices[face[1]]).add(vertices[face[2]]).div(3);
                            for(int vertex : face)
                            {
                                const vec offset = vec(vertices[vertex]).sub(centroid);
                                vec2 uv(tangent.dot(offset), bitangent.dot(offset));
                                gle::attrib(vec(center).add(vertices[vertex]));
                                gle::attrib(uv.mul(p.texture.scale).add(p.texture.uv));
                                gle::attrib(tint, alpha);
                            }
                        }
                    }
                    if(bound) gle::end();
                }
            };

            template<int T>
            struct bulletimpactrenderer : quadparticlerenderer
            {
                int firstkind, lastkind;

                bulletimpactrenderer(const char *texture, int flags, int firstkind, int lastkind, float softdistance = 0)
                    : quadparticlerenderer(texture, flags), firstkind(firstkind), lastkind(lastkind)
                {
                    softblenddistance = softdistance;
                }

                void init(int n) override
                {
                    quadparticlerenderer::init(min(n, MAX_BULLET_IMPACT_PARTICLES));
                }

                bool haswork() override
                {
                    loopv(bulletimpactparticles)
                    {
                        int kind = bulletimpactparticles[i].kind;
                        if(kind >= firstkind && kind <= lastkind) return true;
                    }
                    return false;
                }

                particle *addpart(const vec &, const vec &, int, int, float, int) override
                {
                    return NULL;
                }

                void genverts() override
                {
                    static const vec2 uv[] = { vec2(0, 0), vec2(1, 0), vec2(1, 1), vec2(0, 1) };
                    numparts = 0;
                    loopv(bulletimpactparticles)
                    {
                        const bulletimpactparticle &p = bulletimpactparticles[i];
                        if(p.kind < firstkind || p.kind > lastkind) continue;
                        if(numparts >= maxparts) break;

                        float age = (lastmillis-p.born)*0.001f, life = clamp((lastmillis-p.born)/float(p.lifetime), 0.0f, 1.0f);
                        float size = p.size, opacity = p.density*(1-life)*(1-life);
                        bvec color = bvec::hexcolor(p.color);
                        if(p.kind == IMPACT_SPARK)
                        {
                            vec tint = sparkcolor(p.heat*(1 - life));
                            color = bvec(uchar(tint.x), uchar(tint.y), uchar(tint.z));
                            opacity = 1.0f - life*life;
                        }
                        else if(p.kind >= IMPACT_SMOKE)
                        {
                            size = sqrtf(p.size*p.size + p.expansion*age);
                            opacity = p.density*(1-life)*p.size/size;
                        }

                        partvert *quad = verts + 4*numparts++;
                        if(T == PT_PART) rotatedparticlequad(p.pos, size, quad, p.rotation);
                        else if(vec().cross(vec(p.tail).sub(camera1->o), vec(p.tail).sub(p.pos)).squaredlen() < 1e-8f)
                            particlequad(p.pos, size, quad);
                        else particletape(p.pos, p.tail, 4.0f*size, quad);
                        const bvec4 rgba(color.r, color.g, color.b, uchar(clamp(opacity, 0.0f, 1.0f)*255));
                        loopj(4)
                        {
                            // Keep expanding quads on the open side of the launch surface and the latest wall.
                            float fraction = 1;
                            loopk(2)
                            {
                                float start = p.walls[k].dist(p.pos), end = p.walls[k].dist(quad[j].pos);
                                if(start >= 0 && end < 0) fraction = min(fraction, start/(start-end));
                            }
                            quad[j].pos.lerp(p.pos, quad[j].pos, fraction);
                            quad[j].color = rgba;
                            quad[j].tc = uv[j];
                        }
                    }
                }
            };

            struct ImpactRenderers
            {
                bulletimpactrenderer<PT_TAPE> sparks{"<mad:2.0,-0.04><mix:0,0,0,0><mad:0,1>packages/particles/flare.jpg",
                                                     PT_TAPE|PT_BRIGHT, IMPACT_SPARK, IMPACT_SPARK};
                bulletfragmentrenderer fragments;
                bulletimpactrenderer<PT_PART> smoke{"<grey>packages/particles/smoke.png", PT_PART|PT_LERP|PT_SOFT,
                                                    IMPACT_SMOKE, IMPACT_DUST, 0.8f};
                // After greyscale conversion the second channel is alpha. Boost the mask while keeping its transparent edges.
                bulletimpactrenderer<PT_PART> tintedSmoke{"<grey><mad:2.5>packages/particles/smoke.png", PT_PART|PT_LERP|PT_SOFT,
                                                          IMPACT_TINTED_SMOKE, IMPACT_TINTED_SMOKE, 0.8f};
            };

            ImpactRenderers &impactRenderers()
            {
                // The engine registers these batches from a separate translation unit.
                static ImpactRenderers renderers;
                return renderers;
            }

            const int GRAY_IMPACT_SMOKE = 0x8E867F;

            int impactsmokecolor(const bulletimpacttexture &surface)
            {
                vec color = vec::hexcolor(surface.tint.tohexcolor());
                if(surface.diffuse && surface.diffuse->hascolorsamples)
                {
                    const int grid = Texture::COLOR_GRID_SIZE, wrap = surface.diffuse->clamp;
                    int cell[2];
                    loopi(2)
                    {
                        float coord = surface.uv[i];
                        if(!(wrap&(1<<i)))
                        {
                            if(wrap&(0x100<<i))
                            {
                                coord -= 2*floorf(coord*0.5f);
                                coord = min(coord, 2-coord);
                            }
                            else coord -= floorf(coord);
                        }
                        cell[i] = min(int(clamp(coord, 0.0f, 1.0f)*grid), grid-1);
                    }
                    color.mul(vec::hexcolor(surface.diffuse->colorsamples[cell[1]][cell[0]].tohexcolor()));
                }
                float luminance = color.dot(vec(0.21f, 0.72f, 0.07f));
                float brightness = clamp(luminance*1.12f+0.07f, 0.38f, 0.85f);
                return color.sub(luminance).mul(1.75f).add(brightness).tohexcolor();
            }

            bool emitImprovedImpact(const vec &from, const vec &end, float strength, int sparkscale)
            {
                // The shot ray stops just inside world geometry. Remote endpoints also have network quantization.
                const float endpointtolerance = 0.25f;
                if(!improvedbulletimpacts || camera1->o.dist(end) > ibidistance + endpointtolerance) return false;
                if(!canaddparticles()) return true;

                vec incoming = vec(end).sub(from);
                float length = incoming.magnitude();
                if(length <= BULLET_IMPACT_CLEARANCE) return true;
                incoming.div(length);

                bulletimpactsurface surface;
                float limit = length + endpointtolerance;
                float distance = tracebulletimpact(from, incoming, limit, surface, true);
                if(distance >= limit || fabsf(distance-length) > endpointtolerance || distance <= BULLET_IMPACT_CLEARANCE ||
                   surface.normal.iszero())
                    return camera1->o.dist(end) <= ibidistance;
                const vec normal = vec(surface.normal).safenormalize(), contact = vec(from).madd(incoming, distance);
                if(camera1->o.dist(contact) > ibidistance) return false;

                const float alignment = incoming.dot(normal), incidence = clamp(-alignment, 0.0f, 1.0f);
                const vec reflected = vec(incoming).madd(normal, -2*alignment);
                const vec tangent = vec().cross(fabsf(normal.z) < 0.9f ? vec(0, 0, 1) : vec(1, 0, 0), normal).normalize();
                const vec bitangent = vec().cross(normal, tangent);
                float backoff = clamp(0.002f/max(incidence, 0.001f), BULLET_IMPACT_CLEARANCE, 0.2f);
                vec spawn = vec(from).madd(incoming, max(distance-backoff, 0.0f));
                bulletimpactsurface clearance;
                float spawnrange = max(0.65f, MAX_FRAGMENT_RADIUS*ibifragmentsize + 0.06f);
                float room = tracebulletimpact(spawn, normal, spawnrange + BULLET_IMPACT_CLEARANCE, clearance, false);
                if(room <= 0 || !insideworld(spawn)) return true;
                float freeoffset = max(room-BULLET_IMPACT_CLEARANCE, 0.0f);

                const bulletimpactmaterial &material = getbulletimpactmaterial(surface);
                const bulletimpacttexture impacttexture(surface, contact, material.chipcolor);
                ImpactRenderers &renderers = impactRenderers();
                const int capacity = renderers.sparks.maxparts;
                loopi(IMPACT_PARTICLES)
                {
                    bool spark = i == IMPACT_SPARK, chip = i == IMPACT_CHIP, aerosol = i >= IMPACT_SMOKE, smoke = i == IMPACT_SMOKE;
                    vec origin = vec(spawn).madd(normal, min(freeoffset, aerosol ? 0.65f : 0.18f));
                    if(!insideworld(origin)) origin = spawn;
                    float coupling = spark ? 1.0f-0.42f*incidence : 0.32f+0.68f*incidence;
                    int count = int(material.amount[i]*strength*coupling + bulletimpactrandom());
                    if(spark) count *= sparkscale;
                    // Keep a gray puff and a tinted puff even when this impact would emit only one.
                    if(smoke && count == 1) ++count;
                    count = chip ? min(count, ibifragmentmaxamount, renderers.fragments.capacity-bulletfragments.length()) :
                                   min(count, capacity-bulletimpactparticles.length());
                    int smokecolor = smoke && count > 1 ? impactsmokecolor(impacttexture) : GRAY_IMPACT_SMOKE;
                    loopj(count)
                    {
                        bool tinted = smoke && j%3 != 0;
                        float azimuth = bulletimpactrange(0, 2*M_PI);
                        float spread = sqrtf(bulletimpactrandom())*(0.13f + 1.02f*incidence);
                        vec direction = vec(reflected).mul(1.0f-0.58f*incidence)
                                                     .madd(normal, bulletimpactrange(0.05f, aerosol ? 0.4f : 0.27f))
                                                     .madd(tangent, spread*cosf(azimuth))
                                                     .madd(bitangent, spread*sinf(azimuth)).normalize();
                        if(chip)
                        {
                            float sample = bulletimpactrandom();
                            float radius = (0.16f + (MAX_FRAGMENT_RADIUS-0.16f)*sample*sample)*ibifragmentsize;
                            physent body;
                            body.type = ENT_BOUNCE;
                            body.radius = body.xradius = body.yradius = body.eyeheight = body.aboveeye = radius;
                            body.o = vec(spawn).madd(normal, min(freeoffset, radius+0.06f));
                            vec unused;
                            if(insideworld(body.o) && !collidebulletfragment(body, vec(0, 0, 0), unused))
                            {
                                vec velocity = direction.mul(bulletimpactrange(20, 65)*sqrtf(strength));
                                bulletfragments.add(bulletfragment(impacttexture, material, body.o, velocity, radius));
                            }
                            continue;
                        }
                        float speed = spark ? bulletimpactrange(90, 310) : bulletimpactrange(23, 60);
                        bulletimpactparticle &p = bulletimpactparticles.add();
                        p.pos = p.tail = origin;
                        p.velocity = direction.mul(speed*sqrtf(strength));
                        p.walls[0].toplane(normal, contact);
                        p.walls[1] = p.walls[0];
                        p.kind = tinted ? IMPACT_TINTED_SMOKE : i;
                        p.born = p.updated = lastmillis;
                        p.bounces = 0;
                        p.rotation = int(bulletimpactrange(0, 32));
                        p.phase = bulletimpactrange(0, 2*M_PI);
                        p.heat = spark ? bulletimpactrange(0.84f, 1.0f) : 0;
                        p.sparkpath = 0;
                        p.sparkscale = sparkscale;
                        p.size = spark ? bulletimpactrange(0.09f, 0.20f)*sparkscale : bulletimpactrange(1.55f, 3.3f);
                        if(tinted) p.size *= 1.25f;
                        p.expansion = aerosol ? bulletimpactrange(14, 29) : 0;
                        p.density = aerosol ? bulletimpactrange(0.76f, 1.0f) : 1;
                        p.drag = spark ? bulletimpactrange(1.5f, 3.1f) : bulletimpactrange(8, 15);
                        p.lifetime = int(spark ? bulletimpactrange(170, 510) : bulletimpactrange(420, smoke ? 1100 : 850));
                        p.color = smoke ? (tinted ? smokecolor : GRAY_IMPACT_SMOKE) : material.dustcolor;
                        if(spark)
                        {
                            vec color = sparkcolor(p.heat).div(255.0f);
                            if(particles::emitspark("bullet_impact_sparks", p.pos, p.velocity, color, p.size, p.lifetime*0.001f, p.drag,
                                                    material.restitution, material.friction)) bulletimpactparticles.drop();
                        }
                    }
                }
                renderers.sparks.lastupdate = renderers.smoke.lastupdate = renderers.tintedSmoke.lastupdate = -1;
                return true;
            }

            bool movebulletimpactparticle(bulletimpactparticle &p, float dt, float age)
            {
                bool aerosol = p.kind >= IMPACT_SMOKE, spark = p.kind == IMPACT_SPARK;
                if(aerosol)
                {
                    float phase = p.phase + 13*age;
                    vec turbulence(sinf(phase), cosf(0.71f*phase+p.phase), sinf(0.87f*phase));
                    p.velocity.madd(turbulence, 19*dt);
                    p.velocity.z += (p.kind == IMPACT_DUST ? -21.0f : 33.0f*expf(-1.5f*age))*dt;
                }
                else p.velocity.z -= 125.0f*dt;
                p.velocity.mul(expf(-p.drag*dt));

                // Consume the remaining movement after a hit, including glancing contact in corners.
                loopi(3)
                {
                    vec direction = p.velocity;
                    float travel = direction.magnitude()*dt;
                    if(travel < 1e-5f) break;
                    direction.mul(dt/travel);
                    bulletimpactsurface surface;
                    float limit = travel + BULLET_IMPACT_CLEARANCE;
                    float contact = tracebulletimpact(p.pos, direction, limit, surface, false);
                    float step = contact >= limit ? travel : clamp(contact-BULLET_IMPACT_CLEARANCE, 0.0f, travel);
                    if(step > 0)
                    {
                        p.pos.madd(direction, step);
                        if(spark) p.sparkpath = min(p.sparkpath+step, 7.0f*p.sparkscale);
                    }
                    if(!insideworld(p.pos)) return false;
                    if(contact >= limit) break;
                    if(surface.normal.iszero()) return false;

                    const vec normal = vec(surface.normal).safenormalize();
                    const vec wallpoint = vec(p.pos).madd(direction, contact-step);
                    p.walls[1].toplane(normal, wallpoint);
                    float inward = min(p.velocity.dot(normal), 0.0f);
                    p.velocity.madd(normal, -inward);
                    if(aerosol) p.velocity.mul(0.88f);
                    else
                    {
                        const bulletimpactmaterial &material = getbulletimpactmaterial(surface);
                        p.velocity.mul(1-material.friction).madd(normal, -inward*material.restitution);
                        p.heat *= 0.62f;
                        p.sparkpath = 0;
                        if(++p.bounces >= 4 || p.velocity.squaredlen() < 16) return false;
                    }
                    dt *= max(1.0f-contact/travel, 0.0f);
                }
                return true;
            }

            void updateImpactParticles()
            {
                if(!improvedbulletimpacts)
                {
                    bulletimpactparticles.setsize(0);
                    bulletfragments.setsize(0);
                    return;
                }
                updatebulletfragments();
                for(int i = bulletimpactparticles.length()-1; i >= 0; --i)
                {
                    bulletimpactparticle &p = bulletimpactparticles[i];
                    bool alive = lastmillis-p.born < p.lifetime;
                    bool moved = p.updated < lastmillis;
                    while(alive && p.updated < lastmillis)
                    {
                        int millis = min(lastmillis-p.updated, 16);
                        p.updated += millis;
                        alive = movebulletimpactparticle(p, millis*0.001f, (p.updated-p.born)*0.001f);
                    }
                    if(!alive) bulletimpactparticles.removeunordered(i);
                    else if(moved && p.kind == IMPACT_SPARK)
                    {
                        float speed = p.velocity.magnitude();
                        vec back = vec(p.velocity).safenormalize().neg();
                        float length = min(p.sparkpath, speed*0.026f*p.sparkscale);
                        bulletimpactsurface surface;
                        float hit = tracebulletimpact(p.pos, back, length, surface, false);
                        if(hit < length) length = max(hit-BULLET_IMPACT_CLEARANCE, 0.0f);
                        p.tail = vec(p.pos).madd(back, length);
                    }
                }
            }
        }

        partrenderer &getParticleRenderer(ParticleRenderer kind)
        {
            ImpactRenderers &renderers = impactRenderers();
            partrenderer *const batches[] = { &renderers.sparks, &renderers.fragments, &renderers.smoke, &renderers.tintedSmoke };
            return *batches[static_cast<int>(kind)];
        }

        void clear()
        {
            bulletimpactparticles.setsize(0);
        }

        void update()
        {
            updateImpactParticles();
        }

        void emitBulletImpact(Weapon weapon, const vec &from, const vec &end, bool legacySmoke)
        {
            const bool shotgun = weapon == Weapon::Shotgun;
            float strength = ibipistolstrength;
            switch(weapon)
            {
                case Weapon::Shotgun: strength = ibishotgunstrength; break;
                case Weapon::Chaingun: strength = ibichaingunstrength; break;
                case Weapon::Rifle: strength = ibiriflestrength; break;
                case Weapon::Pistol: break;
            }
            if(emitImprovedImpact(from, end, strength, shotgun ? 1 : 2)) return;

            particle_splash(PART_SPARK, shotgun ? 20 : 200, 250, end, 0xFFC36A, 0.24f, 150, 2, true);
            if(!legacySmoke) return;
            if(shotgun) particle_splash(PART_SMOKE, 2, 750, end, 0x554433, 4.0f, 30, -100);
            else if(weapon == Weapon::Rifle) particle_splash(PART_SMOKE, 4, 1000, end, 0x4A3A3A, 5.0f, 40, -100);
            else particle_splash(PART_SMOKE, 3, 750, end, 0x554433, 5.0f, 40, -100);
        }
    }
}
