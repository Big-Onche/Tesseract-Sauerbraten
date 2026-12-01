// Small, world-only bouncers with their own lifetime and rendering.
FVAR(ibifragmentsize, 0.25f, 2.0f, 2.0f);
VAR(ibifragmentlifetime, 250, 2000, 5000);
VAR(ibifragmentmaxamount, 0, 5, 32);

static const float MAX_FRAGMENT_RADIUS = 0.60f;

struct bulletfragmentmesh
{
    int numvertices, numfaces;
    vec vertices[6];
    uchar faces[8][3];
};

static const bulletfragmentmesh fragmentmeshes[] =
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

    bulletfragment(const bulletimpacttexture &texture, const bulletimpactmaterial &material, const vec &pos, const vec &velocity, float radius)
        : pos(pos), velocity(velocity), ground(0, 0, 0), texture(texture), material(&material), radius(radius), rollingfriction(material.friction),
          updated(lastmillis), settled(false)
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

static vector<bulletfragment> bulletfragments;

static void fragmentvertices(const bulletfragment &fragment, vec (&vertices)[6])
{
    loopi(fragment.mesh->numvertices)
        vertices[i] = fragment.orientation.rotate(vec(fragment.mesh->vertices[i]).mul(fragment.shape)).mul(fragment.radius);
}

static void settlefragment(bulletfragment &fragment)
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

static bool advancefragment(physent &body, const vec &motion, vec &normal)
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

static bool movefragment(bulletfragment &fragment, float dt)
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

static void updatebulletfragments()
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

static bulletfragmentrenderer impactchips;
