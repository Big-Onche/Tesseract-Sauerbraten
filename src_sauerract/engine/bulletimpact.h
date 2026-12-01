// Cosmetic hitscan impacts, included by renderparticles.cpp.
VARP(improvedbulletimpacts, 0, 0, 1);
VARP(ibidistance, 128, 256, 4096);

enum { IMPACT_SPARK, IMPACT_CHIP, IMPACT_SMOKE, IMPACT_DUST, IMPACT_PARTICLES, IMPACT_TINTED_SMOKE };

struct bulletimpactmaterial
{
    float amount[IMPACT_PARTICLES];
    float restitution, friction;
    int chipcolor, dustcolor;
};

static const bulletimpactmaterial &getbulletimpactmaterial(const bulletimpactsurface &surface)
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

struct bulletimpactparticle
{
    vec pos, velocity, tail;
    plane walls[2];
    float size, expansion, density, drag, phase, heat, sparkpath;
    int kind, born, updated, lifetime, rotation, bounces, color, sparkscale;
};

static const int MAX_BULLET_IMPACT_PARTICLES = 768;
static const float BULLET_IMPACT_CLEARANCE = 0.025f;
static vector<bulletimpactparticle> bulletimpactparticles;

static float bulletimpactrandom()
{
    static uint state = 0x57DCC9E5u;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return (state >> 8)*(1.0f/16777216.0f);
}

static float bulletimpactrange(float low, float high)
{
    return low + (high-low)*bulletimpactrandom();
}

#include "bulletdebris.h"

template<int T>
struct bulletimpactrenderer : varenderer<T>
{
    int firstkind, lastkind;

    bulletimpactrenderer(const char *texture, int flags, int firstkind, int lastkind, float softdistance = 0)
        : varenderer<T>(texture, flags), firstkind(firstkind), lastkind(lastkind)
    {
        this->softblenddistance = softdistance;
    }

    void init(int n)
    {
        varenderer<T>::init(min(n, MAX_BULLET_IMPACT_PARTICLES));
    }

    bool haswork()
    {
        loopv(bulletimpactparticles)
        {
            int kind = bulletimpactparticles[i].kind;
            if(kind >= firstkind && kind <= lastkind) return true;
        }
        return false;
    }

    void genverts()
    {
        static const vec2 uv[] = { vec2(0, 0), vec2(1, 0), vec2(1, 1), vec2(0, 1) };
        this->numparts = 0;
        loopv(bulletimpactparticles)
        {
            const bulletimpactparticle &p = bulletimpactparticles[i];
            if(p.kind < firstkind || p.kind > lastkind) continue;
            if(this->numparts >= this->maxparts) break;

            float age = (lastmillis-p.born)*0.001f, life = clamp((lastmillis-p.born)/float(p.lifetime), 0.0f, 1.0f);
            float size = p.size, opacity = p.density*(1-life)*(1-life);
            bvec color = bvec::hexcolor(p.color);
            if(p.kind == IMPACT_SPARK)
            {
                const vec white(255, 250, 197), orange(255, 119, 27), red(95, 9, 3);
                float heat = clamp(p.heat*(1-life), 0.0f, 1.0f);
                vec tint = heat > 0.5f ? vec(orange).lerp(white, 2*heat-1) : vec(red).lerp(orange, 2*heat);
                color = bvec(uchar(tint.x), uchar(tint.y), uchar(tint.z));
                opacity *= p.heat;
            }
            else if(p.kind >= IMPACT_SMOKE)
            {
                size = sqrtf(p.size*p.size + p.expansion*age);
                opacity = p.density*(1-life)*p.size/size;
            }

            partvert *verts = this->verts + 4*this->numparts++;
            if(T == PT_TAPE && vec().cross(vec(p.tail).sub(camera1->o), vec(p.tail).sub(p.pos)).squaredlen() < 1e-8f)
                genpos<PT_PART>(p.pos, p.tail, size, 0, 0, verts);
            else genrotpos<T>(p.pos, p.tail, size, 0, 0, verts, p.rotation);
            const bvec4 rgba(color.r, color.g, color.b, uchar(clamp(opacity, 0.0f, 1.0f)*255));
            loopj(4)
            {
                // Keep expanding quads on the open side of the launch surface and the latest wall.
                float fraction = 1;
                loopk(2)
                {
                    float start = p.walls[k].dist(p.pos), end = p.walls[k].dist(verts[j].pos);
                    if(start >= 0 && end < 0) fraction = min(fraction, start/(start-end));
                }
                verts[j].pos.lerp(p.pos, verts[j].pos, fraction);
                verts[j].color = rgba;
                verts[j].tc = uv[j];
            }
        }
    }
};

static bulletimpactrenderer<PT_TAPE> impactsparks("packages/particles/flare.jpg", PT_TAPE|PT_BRIGHT, IMPACT_SPARK, IMPACT_SPARK);
static bulletimpactrenderer<PT_PART> impactplumes("<grey>packages/particles/smoke.png", PT_PART|PT_LERP|PT_SOFT, IMPACT_SMOKE, IMPACT_DUST, 0.8f);
// After greyscale conversion the second channel is alpha. Boost the mask while keeping its transparent edges.
static bulletimpactrenderer<PT_PART> impacttintedplumes("<grey><mad:2.5>packages/particles/smoke.png", PT_PART|PT_LERP|PT_SOFT,
                                                        IMPACT_TINTED_SMOKE, IMPACT_TINTED_SMOKE, 0.8f);

static const int GRAY_IMPACT_SMOKE = 0x8E867F;

static int impactsmokecolor(const bulletimpacttexture &surface)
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

bool particle_bulletimpact(const vec &from, const vec &end, float strength, int sparkscale)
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
    const int capacity = impactsparks.maxparts;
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
        count = chip ? min(count, ibifragmentmaxamount, impactchips.capacity-bulletfragments.length()) :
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
        }
    }
    impactsparks.lastupdate = impactplumes.lastupdate = impacttintedplumes.lastupdate = -1;
    return true;
}

static bool movebulletimpactparticle(bulletimpactparticle &p, float dt, float age)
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

static void updatebulletimpactparticles()
{
    if(!improvedbulletimpacts)
    {
        bulletimpactparticles.setsize(0);
        impactchips.reset();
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
