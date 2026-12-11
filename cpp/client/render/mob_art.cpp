#include "client/render/mob_art.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>
#include <cassert>

#include "client/ui/draw.h"
#include "client/ui/theme.h"
#include "shared/core/types.h"
#include "shared/game/constants.h"
#include "svg.h"

namespace flix
{

    std::uint32_t outlineOf(std::uint32_t rgb) { return ui::shade(rgb, 0.8); }

    namespace
    {

        /// gardn's seeded PRNG, transcribed from `Helpers/Math.cc`.
        ///
        /// The point of it is that a rock's facets are a function of its RADIUS and
        /// nothing else: two clients drawing the same rock cut it the same way without
        /// a byte about the shape crossing the wire, and one rock keeps its own outline
        /// for as long as it lives rather than shimmering into a new one every frame.
        class SeedGenerator
        {
        public:
            explicit SeedGenerator(std::uint32_t seed) : seed_(seed) {}

            /// [0, 1).
            double next()
            {
                seed_ *= 167436543u;
                seed_ += 5832385u;
                seed_ *= (76372345u + seed_);
                seed_ += 937323u;
                return static_cast<double>(seed_ % 65536u) / 65536.0;
            }

            /// (-1, 1).
            double binext() { return next() * 2.0 - 1.0; }

        private:
            std::uint32_t seed_;
        };

        /// One step of libc++'s linear congruential engines, mod 2^31 - 1:
        /// minstd_rand0 multiplies by 16807, minstd_rand by 48271. florr scatters a
        /// mob's random details from one seeded off its id.
        std::uint32_t minstdStep(std::uint32_t x, std::uint32_t multiplier)
        {
            return static_cast<std::uint32_t>((static_cast<std::uint64_t>(x) * multiplier) % 2147483647u);
        }

        /// uniform_real_distribution<float>'s [0, 1) from one draw of those engines,
        /// as libc++ computes it: (x - 1) / 2^31, in float.
        float minstdUnit(std::uint32_t x)
        {
            return static_cast<float>(x - 1u) * 4.656612873077393e-10f;
        }

        /// The most facets or spines a body is cut into.
        ///
        /// gardn's counts are `4 + radius/10` and `5 + radius/10`, over mobs whose
        /// radius never passes 60. Ours reach 43x their base size at the top of the
        /// rarity ladder, where those formulae would ask for hundreds of vertices to
        /// draw detail finer than the outline around it. The cap binds only past a
        /// radius of ~600 -- a mob wider than half the viewport -- and everything below
        /// it is gardn's own number.
        constexpr int kMaxFacets = 64;

        int facetCount(double radius, int base)
        {
            // Clamped before the conversion, not after: a radius large enough to
            // overflow the int is nonsense rather than a very detailed rock, and the
            // conversion itself would be undefined.
            const double n = base + std::min(radius, 10.0 * kMaxFacets) / 10.0;
            return std::clamp(static_cast<int>(n), base, kMaxFacets);
        }

        void roundStrokes(Canvas &canvas, double width)
        {
            canvas.setLineWidth(static_cast<float>(width));
            canvas.setLineCap("round");
            canvas.setLineJoin("round");
        }

        /// florr's colour scale: each channel times `f` in square-root space, which is
        /// `c * f * f`, rounded half up. florr cuts every shade of a mob from one base
        /// colour this way; a part it fills at 0.9 of the base is `shadeOf(base, 0.9)`.
        constexpr std::uint32_t shadeOf(std::uint32_t rgb, double f) { return ui::shade(rgb, f * f); }

        /// Where one of the assembler's two dial needles points at `clockMs`, in
        /// radians.
        ///
        /// florr (0x100726660) re-aims each needle at a fresh U(-2pi, 2pi) every
        /// 200-1500 ms and eases it there, keeping 85% of the gap each 60 fps frame;
        /// the angle lives on the mob. A painter keeps nothing, so the aims are a
        /// hash of the mob's seed, the dial and the aim's number, laid on an 850 ms
        /// grid jittered by +-300 (gaps of 250-1450 ms), and the ease is replayed
        /// from four aims back -- by then what came before has decayed below a
        /// thousandth of a turn.
        double assemblerNeedle(std::uint32_t seed, int dial, double clockMs)
        {
            constexpr double kPitch = 850.0;
            constexpr double kJitter = 600.0;
            constexpr double kKeepPerFrame = 0.85;
            constexpr double kFrameMs = 1000.0 / 60.0;
            const auto unit = [&](long long k, std::uint32_t salt)
            {
                std::uint64_t x = (static_cast<std::uint64_t>(seed) << 32) ^
                                  static_cast<std::uint64_t>(k) * 0x9E3779B97F4A7C15ull ^
                                  (static_cast<std::uint64_t>(dial) + 1) * 0xC2B2AE3D27D4EB4Full ^ salt;
                x ^= x >> 30;
                x *= 0xBF58476D1CE4E5B9ull;
                x ^= x >> 27;
                x *= 0x94D049BB133111EBull;
                x ^= x >> 31;
                return static_cast<double>(x >> 11) * (1.0 / 9007199254740992.0);
            };
            const auto start = [&](long long k)
            { return k * kPitch + (unit(k, 1u) - 0.5) * kJitter; };
            const auto aim = [&](long long k)
            { return (unit(k, 2u) * 2.0 - 1.0) * kTau; };
            const auto eased = [&](double from, double to, double ms)
            {
                return to + (from - to) * std::pow(kKeepPerFrame, std::max(0.0, ms) / kFrameMs);
            };

            long long k = static_cast<long long>(std::floor(clockMs / kPitch));
            while (start(k + 1) <= clockMs)
                ++k;
            while (start(k) > clockMs)
                --k;
            double angle = aim(k - 5);
            for (long long j = k - 4; j < k; ++j)
                angle = eased(angle, aim(j), start(j + 1) - start(j));
            return eased(angle, aim(k), clockMs - start(k));
        }

        /// The blend florr moves claws, mandibles and wings by, 0..1: a slow idle
        /// cycle on the mob's clock, cross-faded by `aggro` into one three times as
        /// fast -- a mob that has locked on snaps and buzzes, one that is wandering
        /// flexes.
        double clawBeat(const MobArtAttributes &attr)
        {
            const double idle = 0.5 - 0.5 * std::cos(attr.clockMs * 0.01);
            const double frantic = 0.5 - 0.5 * std::cos(attr.clockMs * 0.03);
            const double blend = std::clamp(attr.aggro, 0.0, 1.0);
            return idle * (1.0 - blend) + frantic * blend;
        }

        /// gardn's own animation phase, in radians. gardn steps it every frame it
        /// draws a mob, by `(1 + 0.75 * |step|) * 0.075` -- 0.075 a frame, 4.5 rad/s at
        /// its 60 fps, plus 0.05625 for every unit the body moved that frame -- so a
        /// gardn bug's mandibles and wings keep time and hurry as it runs. That is the
        /// mob's clock and the ground it has covered.
        double gardnPhase(const MobArtAttributes &attr)
        {
            return attr.clockMs * 0.0045 + attr.distance * 0.05625;
        }

        /// gardn's SET_BASE_COLOR: the colour a body is filled with, `own` on a wild
        /// mob and the flower's yellow on a summon. Every shade a painter cuts from
        /// it -- outlines, marks, a dark ladybug's spots -- is cut from the yellow
        /// then too.
        std::uint32_t bodyColor(const MobArtAttributes &attr, std::uint32_t own)
        {
            return attr.pet ? kPetBodyColor : own;
        }

        /// A rim florr writes down as its own literal rather than cutting from the
        /// body. A summon's is the yellow's gardn outline, as every rim gardn derives
        /// from a base is.
        std::uint32_t rimColor(const MobArtAttributes &attr, std::uint32_t own)
        {
            return attr.pet ? outlineOf(kPetBodyColor) : own;
        }

        // --- quadratic Bézier helpers, for cutting the hel beetle's shell ----------

        struct Pt
        {
            double x, y;
        };

        Pt quadAt(Pt p0, Pt p1, Pt p2, double t)
        {
            const double u = 1.0 - t;
            return {u * u * p0.x + 2 * t * u * p1.x + t * t * p2.x,
                    u * u * p0.y + 2 * t * u * p1.y + t * t * p2.y};
        }

        /// The control point of the piece of a quadratic between parameters a and b
        /// (its blossom at (a, b)).
        Pt quadControl(Pt p0, Pt p1, Pt p2, double a, double b)
        {
            const double w0 = (1 - a) * (1 - b), w1 = (1 - a) * b + a * (1 - b), w2 = a * b;
            return {w0 * p0.x + w1 * p1.x + w2 * p2.x, w0 * p0.y + w1 * p1.y + w2 * p2.y};
        }

        /// The parameter in [0, 1] at which a quadratic monotone in y reaches `y`.
        double quadParamAtY(Pt p0, Pt p1, Pt p2, double y)
        {
            double lo = 0.0, hi = 1.0;
            const bool rising = p2.y > p0.y;
            for (int i = 0; i < 60; ++i)
            {
                const double mid = 0.5 * (lo + hi);
                if ((quadAt(p0, p1, p2, mid).y < y) == rising)
                    lo = mid;
                else
                    hi = mid;
            }
            return 0.5 * (lo + hi);
        }

    } // namespace

    void paintFlowerEyes(Canvas &canvas, double eyeX, double eyeY)
    {
        canvas.save();
        ui::setFill(canvas, 0x000000u);
        canvas.beginPath();
        canvas.ellipse(-7, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
        canvas.moveTo(10.2f, -4.8f);
        canvas.ellipse(7, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
        canvas.fill();
        canvas.clip();
        ui::setFill(canvas, 0xFFFFFFu);
        canvas.beginPath();
        canvas.arc(static_cast<float>(-7 + eyeX), static_cast<float>(-4.8 + eyeY),
                   3, 0, static_cast<float>(kTau));
        canvas.arc(static_cast<float>(7 + eyeX), static_cast<float>(-4.8 + eyeY),
                   3, 0, static_cast<float>(kTau));
        canvas.fill();
        ui::setStroke(canvas, 0x000000u);
        canvas.setLineWidth(1.0f);
        canvas.beginPath();
        canvas.ellipse(-7, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
        canvas.stroke();
        canvas.beginPath();
        canvas.ellipse(7, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
        canvas.stroke();
        canvas.restore();
    }

    MobArt mobArtFor(const std::string &image)
    {
        if (image.empty() || image[0] != '$')
            return MobArt::None;
        const std::string name = image.substr(1);
        if (name == "rock")
            return MobArt::Rock;
        if (name == "cactus")
            return MobArt::Cactus;
        if (name == "sandstorm")
            return MobArt::Sandstorm;
        if (name == "crab")
            return MobArt::Crab;
        if (name == "leech")
            return MobArt::LeechHead;
        if (name == "leech_body")
            return MobArt::LeechBody;
        if (name == "spider")
            return MobArt::Spider;
        if (name == "oracle")
            return MobArt::Oracle;
        if (name == "trader")
            return MobArt::Trader;
        if (name == "titan")
            return MobArt::Titan;
        if (name == "moon")
            return MobArt::Moon;
        if (name == "dice")
            return MobArt::Dice;
        if (name == "bean")
            return MobArt::Bean;
        if (name == "assembler")
            return MobArt::Assembler;
        if (name == "flower")
            return MobArt::Flower;
        if (name == "garbage")
            return MobArt::Garbage;
        // florr's ports, under florr's own names.
        static const std::pair<const char *, MobArt> kFlorr[] = {
            {"scorpion", MobArt::Scorpion},
            {"ladybug", MobArt::Ladybug},
            {"ladybug_dark", MobArt::LadybugDark},
            {"ladybug_shiny", MobArt::LadybugShiny},
            {"bee", MobArt::Bee},
            {"mr_bee", MobArt::MrBee},
            {"ant_baby", MobArt::AntBaby},
            {"ant_worker", MobArt::AntWorker},
            {"ant_soldier", MobArt::AntSoldier},
            {"ant_queen", MobArt::AntQueen},
            {"fire_ant_baby", MobArt::FireAntBaby},
            {"fire_ant_worker", MobArt::FireAntWorker},
            {"fire_ant_soldier", MobArt::FireAntSoldier},
            {"ant_hole", MobArt::AntHole},
            {"fire_ant_burrow", MobArt::FireAntBurrow},
            {"beetle", MobArt::Beetle},
            {"beetle_hel", MobArt::BeetleHel},
            {"hornet", MobArt::Hornet},
            {"wasp", MobArt::Wasp},
            {"wasp_hel", MobArt::WaspHel},
            {"spider_hel", MobArt::SpiderHel},
            {"centipede_hel", MobArt::CentipedeHel},
            {"centipede_hel_body", MobArt::CentipedeHelBody},
            {"centipede", MobArt::Centipede},
            {"centipede_body", MobArt::CentipedeBody},
            {"centipede_evil", MobArt::CentipedeEvil},
            {"centipede_evil_body", MobArt::CentipedeEvilBody},
            {"centipede_desert", MobArt::CentipedeDesert},
            {"centipede_desert_body", MobArt::CentipedeDesertBody},
            {"bubble", MobArt::Bubble},
            {"bumble_bee", MobArt::BumbleBee},
            {"shell", MobArt::Shell},
            {"starfish", MobArt::Starfish},
            {"jellyfish", MobArt::Jellyfish},
            {"dandelion", MobArt::Dandelion},
            {"fly", MobArt::Fly},
            {"leafbug", MobArt::Leafbug},
            {"leafbug_shiny", MobArt::LeafbugShiny},
            {"mantis", MobArt::Mantis},
            {"bush", MobArt::Bush},
            {"roach", MobArt::Roach},
            {"moth", MobArt::Moth},
            {"firefly", MobArt::Firefly},
            {"firefly_magic", MobArt::FireflyMagic},
            {"dummy", MobArt::Dummy},
            {"termite_baby", MobArt::TermiteBaby},
            {"termite_worker", MobArt::TermiteWorker},
            {"termite_soldier", MobArt::TermiteSoldier},
            {"termite_overmind", MobArt::TermiteOvermind},
            {"termite_mound", MobArt::TermiteMound},
            {"termite_egg", MobArt::TermiteEgg},
            {"ant_egg", MobArt::AntEgg},
            {"fire_ant_egg", MobArt::FireAntEgg},
            {"beetle_mummy", MobArt::BeetleMummy},
            {"beetle_pharaoh", MobArt::BeetlePharaoh},
            {"beetle_nazar", MobArt::BeetleNazar},
            {"tomb", MobArt::Tomb},
        };
        for (const auto &[marker, art] : kFlorr)
        {
            if (name == marker)
                return art;
        }
        return MobArt::None;
    }

    // ---------------------------------------------------------------------------
    // Every mob drawn by code, one case each
    // ---------------------------------------------------------------------------
    //
    // Every mob gardn draws is gardn's drawing: the rock, cactus, sandstorm,
    // spider and leech up front, and after the trader the ladybugs, bee, ants,
    // queen, holes, beetle, hornet and centipedes. gardn draws some of those at a
    // fixed size (the ants, bee, centipedes, queen) and those cases scale by the
    // radius gardn gives the mob; the rest scale themselves as gardn does. Their
    // mandibles and wings move on gardnPhase, and their colours are gardn's.
    //
    // The crab, oracle and trader are reference captures. Everything else -- the
    // scorpion, and every mob gardn has no drawing for -- is florr's own client,
    // ported. Those florr cases keep a few rules:
    //
    //   * florr scales each mob by `entity radius / design radius` and then draws
    //     in its design units -- the ant worker for a radius of 20, the scorpion
    //     for 40 -- and so does each case: `scale(radius / design)` and florr's
    //     numbers after it. The body florr draws for that radius is the hitbox,
    //     so these mobs carry no `visual_scale`.
    //   * The colours are florr's constants, and its shades are `shadeOf(base, f)`
    //     rather than a darker hex someone picked.
    //   * A part florr builds from an SVG path string is that same string here,
    //     parsed once into a function-local `static const Path2D` and filled or
    //     stroked as a Path2D. A Path2D is flattened with the transform in force
    //     when it is FILLED on both backends; an immediate path is not (the web
    //     backend bakes its points as they are added), so no case moves the
    //     transform between `beginPath` and `fill`.
    //   * florr's `getFillPath` -- a stroke's outline, filled -- is a stroke at
    //     that width with the same caps and joins.
    //   * Legs step on `distance` (kGaitRadiansPerUnitWalked); claws, mandibles
    //     and wings keep `clockMs` (clawBeat). florr's draw order is kept.
    //   * Facing is +x.
    //
    // Every case but the NPCs' also keeps gardn's summon rule: a pet's body is
    // the flower yellow. The colour it fills its body with goes through
    // bodyColor(), so the shades cut from it follow, and a rim florr writes down
    // as its own literal goes through rimColor(). gardn itself swaps only the
    // mobs it has a SET_BASE_COLOR for -- ants, bee, ladybugs, beetle, hornet,
    // cactus, rock, centipedes, spider, sandstorm, scorpion, ant hole -- and
    // every other case is that rule carried over to its body and rim.

    void paintMobArt(Canvas &canvas, MobArt art, const MobArtAttributes &attr)
    {
        if (attr.radius <= 0.0)
            return;

        // The bee's feelers, which the bumble bee and the moth share outright: a
        // stalk hooked out from the front of the head on each side with a ball on
        // its tip. The -y one first, as florr lays them.
        const auto clubbedFeelers = [&canvas]()
        {
            ui::setStroke(canvas, 0x333333u);
            ui::setFill(canvas, 0x333333u);
            canvas.setLineWidth(3.0f);
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.beginPath();
                canvas.moveTo(25.0f, 5.0f * side);
                canvas.quadraticCurveTo(35.0f, 5.0f * side, 40.0f, 15.0f * side);
                canvas.stroke();
                canvas.beginPath();
                canvas.arc(40.0f, 15.0f * side, 5.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            }
        };

        // The fly's pair of wings, which the moth wears too: two ovals swept back a
        // tenth of a turn from the shoulders, each beating a tenth of a turn about
        // the body's centre on the claw beat, at half opacity. Two fills, not one
        // path: where the wings cross they are twice as dense, as florr's are.
        const auto beatingWings = [&canvas, &attr](std::uint32_t color)
        {
            constexpr double kSweep = kPi / 10.0;
            const double beat = clawBeat(attr);
            ui::setFill(canvas, color, 0.5);
            for (const double side : {-1.0, 1.0})
            {
                canvas.save();
                canvas.rotate(static_cast<float>(side * kSweep * beat));
                canvas.beginPath();
                canvas.ellipse(-7.0f, static_cast<float>(8.0 * side), 12.0f, 9.0f,
                               static_cast<float>(-side * kSweep), 0.0f, static_cast<float>(kTau));
                canvas.fill();
                canvas.restore();
            }
        };

        // One part of an SVG document florr draws whole (its asset painter,
        // 0x1006d28c0) -- the pyramid mobs' wraps, headdress and tomb: a path
        // filled and then outlined, or outlined first where the document says
        // `paint-order: stroke`. kNoPaint skips either half; caps and joins are
        // the document's, SVG's butt and miter where it names none.
        constexpr std::uint32_t kNoPaint = 0xFFFFFFFFu;
        struct SvgPart
        {
            const Path2D *path;
            std::uint32_t fill;
            std::uint32_t stroke;
            float width;
            bool roundCap;
            bool roundJoin;
            bool strokeFirst;
        };
        const auto paintSvgParts = [&canvas](std::initializer_list<SvgPart> parts)
        {
            for (const SvgPart &part : parts)
            {
                const auto fill = [&]
                {
                    if (part.fill == kNoPaint)
                        return;
                    ui::setFill(canvas, part.fill);
                    canvas.fill(*part.path);
                };
                const auto stroke = [&]
                {
                    if (part.stroke == kNoPaint)
                        return;
                    ui::setStroke(canvas, part.stroke);
                    canvas.setLineWidth(part.width);
                    canvas.setLineCap(part.roundCap ? "round" : "butt");
                    canvas.setLineJoin(part.roundJoin ? "round" : "miter");
                    canvas.stroke(*part.path);
                };
                if (part.strokeFirst)
                {
                    stroke();
                    fill();
                }
                else
                {
                    fill();
                    stroke();
                }
            }
        };

        switch (art)
        {
        case MobArt::Rock:
        {
            const double radius = attr.radius;
            const int sides = facetCount(radius, 4);

            // Seeded off the radius alone, in 64 bits so that a boss-sized rock
            // wraps rather than overflowing the conversion.
            SeedGenerator gen(static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(std::floor(radius)) * 1957264ull + 295726ull));

            // gardn's 10% of the radius. Past its own size range that would
            // exceed the facet it displaces -- the chord shrinks towards a
            // constant as the sides multiply while 0.1r does not -- and the
            // outline crosses itself into a scribble. A quarter of the chord is
            // well clear of every deflection the reference range produces, so
            // this is gardn's rock wherever gardn has one.
            const double chord = 2.0 * radius * std::sin(kPi / sides);
            const double deflection = std::min(radius * 0.1, chord * 0.25);

            const std::uint32_t base = bodyColor(attr, attr.baseColor);
            ui::setFill(canvas, base);
            ui::setStroke(canvas, outlineOf(base));
            roundStrokes(canvas, 5.0);
            canvas.beginPath();
            {
                const double x = radius + gen.binext() * deflection;
                const double y = gen.binext() * deflection;
                canvas.moveTo(static_cast<float>(x), static_cast<float>(y));
            }
            for (int i = 1; i < sides; ++i)
            {
                const double angle = kTau * i / sides;
                const double x = std::cos(angle) * radius + gen.binext() * deflection;
                const double y = std::sin(angle) * radius + gen.binext() * deflection;
                canvas.lineTo(static_cast<float>(x), static_cast<float>(y));
            }
            canvas.closePath();
            canvas.fill();
            canvas.stroke();
            break;
        }

        case MobArt::Cactus:
        {
            const double radius = attr.radius;
            const int spines = facetCount(radius, 5);
            const double step = kTau / spines;

            int n = std::max(3, int(radius * 0.142857 + 3.0));
            std::vector<float> px(n + 1), py(n + 1);
            for (int d = 0; d <= n; d++)
            {
                float a = float(double(d) * 6.283185 * (1.0 / n));
                px[d] = radius * std::cos(a);
                py[d] = radius * std::sin(a);
            }
            std::vector<float> sx(2 * n), sy(2 * n);
            for (int d = 0; d < n; d++)
            {
                sx[2 * d] = px[d];
                sy[2 * d] = py[d];
                sx[2 * d + 1] = (px[d] + px[d + 1]) * .25f;
                sy[2 * d + 1] = (py[d] + py[d + 1]) * .25f;
            }
            const float hw = 3.5f;
            int m = 2 * n;
            std::vector<float> ox(m), oy(m);
            for (int i = 0; i < m; i++)
            {
                int a = (i + m - 1) % m, b = (i + 1) % m;
                float ux = sx[i] - sx[a], uy = sy[i] - sy[a], vx = sx[b] - sx[i], vy = sy[b] - sy[i];
                float lu = std::hypot(ux, uy), lv = std::hypot(vx, vy);
                float n1x = -uy / lu, n1y = ux / lu, n2x = -vy / lv, n2y = vx / lv;
                float k = hw / (1 + n1x * n2x + n1y * n2y);
                ox[i] = (n1x + n2x) * k;
                oy[i] = (n1y + n2y) * k;
            }
            canvas.save();
            ui::setFill(canvas, 0x333333);
            roundStrokes(canvas, 7.0);
            
            canvas.beginPath();
            for (int i = 0; i < m; i++)
            {
                if (!i)
                    canvas.moveTo(sx[i] + ox[i], sy[i] + oy[i]);
                else
                    canvas.lineTo(sx[i] + ox[i], sy[i] + oy[i]);
            }
            canvas.closePath();
            for (int i = 0; i < m; i++)
            {
                if (!i)
                    canvas.moveTo(sx[i] - ox[i], sy[i] - oy[i]);
                else
                    canvas.lineTo(sx[i] - ox[i], sy[i] - oy[i]);
            }
            canvas.closePath();
            canvas.fill();
            const std::uint32_t body = bodyColor(attr, attr.baseColor);
            ui::setFill(canvas, body);
            ui::setStroke(canvas, outlineOf(body));
            roundStrokes(canvas, 5.0);
            canvas.beginPath();
            canvas.moveTo(px[0], py[0]);
            for (int d = 1; d <= n; d++)
                canvas.quadraticCurveTo((px[d - 1] + px[d]) * .45f, (py[d - 1] + py[d]) * .45f, px[d], py[d]);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();
            canvas.restore();
            break;
        }

        case MobArt::Sandstorm:
        {
            const double radius = attr.radius;
            // Three hexagons at three different fractions of the same phase, so
            // the layers shear against each other instead of turning as one
            // body. The shape does not scale with the radius -- only the picture
            // does -- which is why the line width has to: it is what rounds the
            // corners off.
            const double spin = attr.animation / 3.0;
            roundStrokes(canvas, radius / 5.0);

            const double shades[3] = {1.0, 0.9, 0.8};
            const double scales[3] = {1.0, 2.0 / 3.0, 1.0 / 3.0};
            const std::uint32_t base = bodyColor(attr, attr.baseColor);
            canvas.save();
            for (int layer = 0; layer < 3; ++layer)
            {
                canvas.rotate(static_cast<float>(spin));
                const std::uint32_t color = ui::shade(base, shades[layer]);
                ui::setFill(canvas, color);
                ui::setStroke(canvas, color);
                const double r = radius * scales[layer];
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(r), 0.0f);
                for (int i = 1; i <= 6; ++i)
                {
                    const double angle = kTau * i / 6.0;
                    canvas.lineTo(static_cast<float>(std::cos(angle) * r),
                                  static_cast<float>(std::sin(angle) * r));
                }
                canvas.fill();
                canvas.stroke();
            }
            canvas.restore();
            break;
        }

        case MobArt::Scorpion:
        {
            // florr's scorpion, drawn for a radius of 40, the length of its
            // body: two claws pinching on the claw beat, eight legs stepping on
            // the ground it covers, a plated body, and a tail segment florr
            // ships as an SVG path with the sting laid over its tip.
            constexpr double kDesign = 40.0;
            /// Every shade of the body is cut from this.
            const std::uint32_t base = bodyColor(attr, 0xDBAB32u);
            constexpr std::uint32_t kLimb = 0x333333u;
            /// The tail segment's outline, in its own asset space: florr parks
            /// it with `translate(-30, 0) scale(0.4) translate(-46.513, -36.112)`.
            static const Path2D tail = svgPathData(
                "M.60856,36.22244c.22547,23.75,8.46627,35.625,31.45093,35.5s51-13,60.42638-35.5"
                "C78.25893-.24285-2.86909-21.41022.60856,36.22244Z");
            /// The four legs a side, each swinging 0.2 rad about its own rest
            /// angle a quarter turn behind the one before -- so the gait
            /// ripples down the flank.
            constexpr double kLegRest[4] = {-0.7, -0.23333333333333334, 0.23333333333333325, 0.7};
            constexpr double kLegLength = 37.0;

            canvas.save();
            const double s = attr.radius / kDesign;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);

            // --- claws -----------------------------------------------------
            // Each is turned about its root at (15, 0) and squashed to 0.7
            // across, so the pinch is a rotation of a flattened blade rather
            // than of the drawing.
            const double pinch = clawBeat(attr);
            ui::setFill(canvas, kLimb);
            ui::setStroke(canvas, kLimb);
            for (const double side : {-1.0, 1.0})
            {
                // The first claw is the one on +y; it closes by turning toward -y.
                const double y = -side;
                canvas.save();
                canvas.translate(15.0f, 0.0f);
                canvas.rotate(static_cast<float>(side * 0.2 * pinch));
                canvas.scale(1.0f, 0.7f);
                canvas.beginPath();
                canvas.moveTo(-10.0f, static_cast<float>(15.0 * y));
                canvas.quadraticCurveTo(15.0f, static_cast<float>(30.0 * y), 35.0f,
                                        static_cast<float>(15.0 * y));
                canvas.quadraticCurveTo(15.0f, static_cast<float>(20.0 * y), -10.0f,
                                        static_cast<float>(5.0 * y));
                canvas.closePath();
                canvas.fill();
                canvas.stroke();
                canvas.restore();
            }

            // --- legs ------------------------------------------------------
            // Still the claws' stroke: florr never sets a width between them.
            // The -y flank is the +y one mirrored through the body's axis.
            const double stride = attr.distance * kGaitRadiansPerUnitWalked;
            canvas.beginPath();
            for (const double side : {-1.0, 1.0})
            {
                for (int k = 0; k < 4; ++k)
                {
                    double angle = kLegRest[k] -
                                   0.2 * std::cos(side * kPi * 0.5 + k * kPi * 0.5 + stride);
                    if (side < 0)
                        angle = -kPi - angle;
                    const double x = std::sin(angle) * kLegLength;
                    const double y = std::cos(angle) * kLegLength;
                    canvas.moveTo(0.0f, 0.0f);
                    canvas.quadraticCurveTo(static_cast<float>(x * 0.8),
                                            static_cast<float>(y * 0.5), static_cast<float>(x),
                                            static_cast<float>(y));
                }
            }
            canvas.stroke();

            // --- body ------------------------------------------------------
            const std::uint32_t rim = shadeOf(base, 0.85);
            ui::setFill(canvas, shadeOf(base, 0.95));
            ui::setStroke(canvas, rim);
            canvas.beginPath();
            canvas.moveTo(0.0f, -30.0f);
            canvas.quadraticCurveTo(40.0f, -20.0f, 40.0f, 0.0f);
            canvas.quadraticCurveTo(40.0f, 20.0f, 0.0f, 30.0f);
            canvas.quadraticCurveTo(-40.0f, 35.0f, -40.0f, 0.0f);
            canvas.quadraticCurveTo(-40.0f, -35.0f, 0.0f, -30.0f);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();

            // The plates across the back, in the body's outline shade.
            canvas.beginPath();
            canvas.moveTo(22.0f, -12.0f);
            canvas.quadraticCurveTo(26.0f, 0.0f, 22.0f, 12.0f);
            canvas.moveTo(7.0f, -18.0f);
            canvas.quadraticCurveTo(10.5f, 0.0f, 7.0f, 18.0f);
            canvas.moveTo(-7.0f, -18.0f);
            canvas.quadraticCurveTo(-10.5f, 0.0f, -7.0f, 18.0f);
            canvas.moveTo(-22.0f, -15.0f);
            canvas.quadraticCurveTo(-27.0f, 0.0f, -22.0f, 15.0f);
            canvas.stroke();

            // --- tail ------------------------------------------------------
            // Laid over the back of the body, in the full base colour and
            // ringed at 0.9 of it; the ring is 15 wide in the asset's own units.
            const std::uint32_t tailRim = shadeOf(base, 0.9);
            canvas.save();
            canvas.translate(-30.0f, 0.0f);
            canvas.scale(0.4f, 0.4f);
            canvas.translate(-46.51258850097656f, -36.1117057800293f);
            ui::setFill(canvas, base);
            canvas.fill(tail);
            ui::setStroke(canvas, tailRim);
            canvas.setLineWidth(15.0f);
            canvas.stroke(tail);
            canvas.restore();

            ui::setStroke(canvas, tailRim);
            canvas.setLineWidth(4.0f);
            canvas.beginPath();
            canvas.moveTo(-26.0f, -4.0f);
            canvas.quadraticCurveTo(-27.5f, 0.0f, -26.0f, 4.0f);
            canvas.moveTo(-36.0f, -5.0f);
            canvas.quadraticCurveTo(-39.0f, 0.0f, -36.0f, 5.0f);
            canvas.stroke();

            // The sting, pointing back up the body from the tail's tip.
            ui::setFill(canvas, kLimb);
            ui::setStroke(canvas, 0x292929u);
            canvas.beginPath();
            canvas.moveTo(-8.0f, 0.0f);
            canvas.lineTo(-15.0f, -7.0f);
            canvas.lineTo(-15.0f, 7.0f);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::Crab:
        {
            // flooooio's MobRendererCrab, drawn at its own design radius of 25:
            // eight legs that swing and two claws that open and close. Facing
            // is +x: the claws lead, the legs splay off the flanks.
            canvas.save();
            canvas.scale(static_cast<float>(attr.radius / 25.0),
                         static_cast<float>(attr.radius / 25.0));

            /// Legs, claws and the line around them: one dark shell-brown for
            /// all of them, as in the reference. Only the carapace takes the
            /// mob's own colour.
            constexpr std::uint32_t kLimb = 0x4D2621u;

            // --- legs ------------------------------------------------------
            // Four a side. Each hangs off a hip spaced along the body's x axis,
            // swings about that hip on its own phase and bends once at the
            // knee; the front pair of a side bends forward and the back pair
            // back, which is what stops all eight from moving as one comb. They
            // step on the ground the crab covers; the claws below keep the clock.
            //
            // The reference walks the canvas transform per leg -- translate to
            // the hip, rotate, draw, translate again to the knee -- and gets its
            // points from it. The points are computed here instead, so the
            // transform never moves inside the path.
            const double gait = attr.distance * kGaitRadiansPerUnitWalked;
            ui::setStroke(canvas, kLimb);
            roundStrokes(canvas, 5.0);
            canvas.beginPath();
            for (int side = 0; side < 2; ++side)
            {
                const double flank = side == 0 ? -1.0 : 1.0;
                for (int i = 0; i < 4; ++i)
                {
                    const double swing = 0.15 * std::sin(gait + flank + 2.0 * i) + 0.15;
                    const double legDir = i < 2 ? 1.0 : -1.0;
                    const double hipX = 4.0 * i - 5.0;
                    const double knee = legDir * 0.7 * (swing + 0.3);
                    const double hip = swing * legDir;
                    const double cosHip = std::cos(hip), sinHip = std::sin(hip);
                    // Hip at the origin, knee 25 down the leg, foot 10 past the bend.
                    const double footX = -10.0 * std::sin(knee);
                    const double footY = 25.0 + 10.0 * std::cos(knee);
                    const auto px = [&](double x, double y)
                    {
                        return static_cast<float>(x * cosHip - y * sinHip + hipX);
                    };
                    const auto py = [&](double x, double y)
                    {
                        return static_cast<float>((x * sinHip + y * cosHip) * flank);
                    };
                    canvas.moveTo(px(0.0, 0.0), py(0.0, 0.0));
                    canvas.lineTo(px(0.0, 25.0), py(0.0, 25.0));
                    canvas.lineTo(px(footX, footY), py(footX, footY));
                }
            }
            canvas.stroke();

            // --- claws -----------------------------------------------------
            // One at a time under its own transform, set BEFORE the path is
            // opened. The reference carries a second, much longer path here --
            // the outline of stroking this one at a width of 2, baked out.
            // Filling this path and then stroking it at 2 is that picture.
            const double clawAngle = 0.15 * std::sin(attr.animation * 2.0) + 0.15;
            ui::setFill(canvas, kLimb);
            ui::setStroke(canvas, kLimb);
            roundStrokes(canvas, 2.0);
            for (int side = 0; side < 2; ++side)
            {
                const double flank = side == 0 ? -1.0 : 1.0;
                canvas.save();
                canvas.translate(12.0f, static_cast<float>(2.0 * flank));
                canvas.scale(1.0f, static_cast<float>(-flank));
                canvas.rotate(static_cast<float>(clawAngle));
                canvas.beginPath();
                canvas.moveTo(0.0f, -14.0f);
                canvas.quadraticCurveTo(11.0f, -20.0f, 16.0f, -9.0f);
                canvas.lineTo(11.0f, -12.0f);
                canvas.lineTo(13.0f, -7.0f);
                canvas.quadraticCurveTo(6.0f, -13.0f, 0.0f, -10.0f);
                canvas.lineTo(0.0f, -14.0f);
                canvas.closePath();
                canvas.fill();
                canvas.stroke();
                canvas.restore();
            }

            // --- carapace --------------------------------------------------
            // Taller than it is wide, and laid over the legs and the claw
            // roots. The reference fills a second baked band for the outline; a
            // stroke at 4 is that band.
            const std::uint32_t carapace = bodyColor(attr, attr.baseColor);
            ui::setFill(canvas, carapace);
            ui::setStroke(canvas, outlineOf(carapace));
            roundStrokes(canvas, 4.0);
            canvas.beginPath();
            canvas.moveTo(0.0f, -23.0f);
            canvas.quadraticCurveTo(-7.4558f, -23.0f, -12.7279f, -16.2635f);
            canvas.quadraticCurveTo(-18.0f, -9.5269f, -18.0f, 0.0f);
            canvas.quadraticCurveTo(-18.0f, 9.5269f, -12.7279f, 16.2635f);
            canvas.quadraticCurveTo(-7.4558f, 23.0f, 0.0f, 23.0f);
            canvas.quadraticCurveTo(7.4558f, 23.0f, 12.7279f, 16.2635f);
            canvas.quadraticCurveTo(18.0f, 9.5269f, 18.0f, 0.0f);
            canvas.quadraticCurveTo(18.0f, -9.5269f, 12.7279f, -16.2635f);
            canvas.quadraticCurveTo(7.4558f, -23.0f, 0.0f, -23.0f);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();

            // The two creases across the shell, in the carapace's own outline
            // colour.
            canvas.beginPath();
            canvas.moveTo(-10.0f, 8.0f);
            canvas.quadraticCurveTo(0.0f, 3.0f, 10.0f, 8.0f);
            canvas.moveTo(-10.0f, -8.0f);
            canvas.quadraticCurveTo(0.0f, -3.0f, 10.0f, -8.0f);
            canvas.stroke();

            canvas.restore();
            break;
        }

            // --- the leech -----------------------------------------------------
            //
            // One tube, painted a joint at a time. The reference strokes a
            // polyline through every segment's centre at width 25 and again at 22;
            // ours cannot see the polyline, so each segment strokes the ONE span it
            // does know -- its own centre to its leader's -- and the spans abut
            // into the same shape.
            //
            // Two rules make that work, and both are the chain pass's doing
            // (placeFollower in mob_ai.cpp): a segment is held exactly
            // `kSegmentSpacingPerRadius` radii behind its leader, and it is turned
            // to point straight AT it with no turn limit. So the leader's centre is
            // at (spacing, 0) in the segment's own frame, every frame, and a
            // round-capped bar to that point lands its cap exactly on the leader's
            // own body.
            //
            // There is deliberately no outline. The reference's is 0.75 units on a
            // body 25 across -- under a pixel at any zoom the game plays at -- and
            // drawing it per segment is the one thing this scheme cannot do: a
            // segment's outline would paint over its leader's fill, and the seam
            // that puts at every joint is exactly the bead-chain look the bar is
            // here to avoid.

        case MobArt::LeechHead:
        {
            // The front cap of the tube, and the beak. The head paints no bar --
            // there is nothing in front of it to reach -- and needs none: the
            // first segment's bar ends its cap on this disc.
            //
            // gardn's beak is drawn at a body radius of 12.5 and opens on an
            // angle the reference streams from the server. Nothing on our wire
            // carries it, so it rides the walk phase instead, exactly as the
            // crab's claws do -- which also means it chomps faster once the
            // leech has locked on.
            const double beakAngle = 0.15 * std::sin(attr.animation) + 0.15;
            canvas.save();
            canvas.scale(static_cast<float>(attr.radius / 12.5),
                         static_cast<float>(attr.radius / 12.5));

            // Beak first, body over it: the reference's order, which is what
            // buries the roots of both mandibles inside the head.
            ui::setStroke(canvas, 0x292929u);
            roundStrokes(canvas, 4.0);
            for (int side = 0; side < 2; ++side)
            {
                const double sign = side == 0 ? -1.0 : 1.0;
                canvas.save();
                canvas.rotate(static_cast<float>(beakAngle * sign));
                canvas.beginPath();
                canvas.moveTo(0.0f, static_cast<float>(10.0 * sign));
                canvas.quadraticCurveTo(11.0f, static_cast<float>(10.0 * sign), 22.0f,
                                        static_cast<float>(5.0 * sign));
                canvas.stroke();
                canvas.restore();
            }

            ui::setFill(canvas, bodyColor(attr, attr.baseColor));
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 12.5f, 0.0f, static_cast<float>(kTau), false);
            canvas.fill();

            canvas.restore();
            break;
        }

        case MobArt::LeechBody:
        {
            // The joint between this segment and the one it is following. A
            // segment whose leader has been killed is promoted to a chain of its
            // own by the server but still draws this bar, so a leech cut in half
            // wears a short nose until it despawns. That is the price of not
            // knowing the chain, and it is the same shape a segment that still
            // HAD a leader would draw.
            ui::setStroke(canvas, bodyColor(attr, attr.baseColor));
            roundStrokes(canvas, attr.radius * 2.0);
            canvas.beginPath();
            canvas.moveTo(0.0f, 0.0f);
            canvas.lineTo(static_cast<float>(attr.radius * kSegmentSpacingPerRadius), 0.0f);
            canvas.stroke();
            break;
        }

        case MobArt::Spider:
        case MobArt::SpiderHel:
        {
            // gardn's spider, drawn at gardn's own body radius of 15: the legs
            // are 35 long against that 15, so they stay the same length against
            // the body at every tier rather than a fixed number of units that a
            // mythic's body would swallow.
            //
            // gardn has no hel spider, so it is florr's (spider_hel, mob 58):
            // the same eight legs in #1F1F1F, drawn for a radius of 17 rather
            // than 15, so its body of 15 sits a little inside the hitbox. A
            // body with a bite out of its front and four fangs in the bite.
            const bool hel = art == MobArt::SpiderHel;
            const double designRadius = hel ? 17.0 : 15.0;
            canvas.save();
            canvas.scale(static_cast<float>(attr.radius / designRadius),
                         static_cast<float>(attr.radius / designRadius));

            // --- legs ------------------------------------------------------
            // Eight curves out of the centre, all one path under the body. As
            // on the scorpion, the endpoint takes the sine on X and the cosine
            // on Y, which splays four down each flank; the pairs swing on
            // alternating sine and cosine so neighbours never move together.
            // They step on the ground the spider covers: one standing still
            // holds its legs still.
            const double gait = attr.distance * kGaitRadiansPerUnitWalked;
            const double s = std::sin(gait) * 0.2;
            const double c = std::cos(gait) * 0.2;
            const double legAngles[8] = {
                -kPi + 0.9 + s,
                -kPi + 0.3 + c,
                -kPi - 0.3 + s,
                -kPi - 0.9 - c,
                -0.9 - s,
                -0.3 + c,
                0.3 - s,
                0.9 - c,
            };
            ui::setStroke(canvas, hel ? 0x1F1F1Fu : 0x333333u);
            roundStrokes(canvas, 5.0);
            canvas.beginPath();
            for (const double angle : legAngles)
            {
                const double x = std::sin(angle) * 35.0;
                const double y = std::cos(angle) * 35.0;
                canvas.moveTo(0.0f, 0.0f);
                canvas.quadraticCurveTo(static_cast<float>(x * 0.8), static_cast<float>(y * 0.5),
                                        static_cast<float>(x), static_cast<float>(y));
            }
            canvas.stroke();

            if (!hel)
            {
                // --- body --------------------------------------------------
                const std::uint32_t body = bodyColor(attr, attr.baseColor);
                ui::setFill(canvas, body);
                ui::setStroke(canvas, outlineOf(body));
                canvas.beginPath();
                canvas.arc(0.0f, 0.0f, 15.0f, 0.0f,
                           static_cast<float>(kTau), false);
                canvas.fill();
                canvas.stroke();
                canvas.restore();
                break;
            }

            // --- fangs -----------------------------------------------------
            // Four slivers 0.16 rad wide, rooted 0.42 rad apart on a circle of
            // radius 15 about (20, 0) -- the curve of the bite -- each reaching
            // 0.6 of the way to that centre, give or take 0.04, on its own
            // phase. Outlined only, at a width of 2.
            ui::setStroke(canvas, 0x1F1F1Fu);
            roundStrokes(canvas, 2.0);
            {
                constexpr double kCentreX = 20.0;
                constexpr double kArc = 15.0;
                const double phase = 0.3 * attr.clockMs + 0.5 * attr.aggroMs;
                for (int i = 0; i < 4; ++i)
                {
                    const double at = (i / 3.0 - 0.5) * 2.0 * 0.63;
                    const double a0 = at + 0.08, a1 = at - 0.08;
                    const Pt root0{kCentreX - kArc * std::cos(a0), -kArc * std::sin(a0)};
                    const Pt root1{kCentreX - kArc * std::cos(a1), -kArc * std::sin(a1)};
                    const double reach = 0.6 + std::sin(phase * 0.015 + 0.72 * i) * 0.04;
                    const Pt mid{(root0.x + root1.x) * 0.5, (root0.y + root1.y) * 0.5};
                    const Pt tip{kCentreX + (mid.x - kCentreX) * reach, mid.y * reach};
                    canvas.beginPath();
                    canvas.moveTo(static_cast<float>(root0.x), static_cast<float>(root0.y));
                    canvas.lineTo(static_cast<float>(root1.x), static_cast<float>(root1.y));
                    canvas.lineTo(static_cast<float>(tip.x), static_cast<float>(tip.y));
                    canvas.closePath();
                    canvas.stroke();
                }
            }

            // --- body ------------------------------------------------------
            // A circle of 15 opened 40.1 degrees either side of the nose, the
            // mouth closed by a curve pulled in to (2, 0). Outlined in 0.9.
            static const Path2D bitten =
                svgPathData("M11.473 9.663A15 15 0 1 1 11.473-9.663Q2 0 11.473 9.663Z");
            const std::uint32_t body = bodyColor(attr, 0x552C24u);
            ui::setFill(canvas, body);
            canvas.fill(bitten);
            ui::setStroke(canvas, shadeOf(body, 0.9));
            roundStrokes(canvas, 5.0);
            canvas.stroke(bitten);
            canvas.restore();
            break;
        }

        case MobArt::Oracle:
        {
            // Built from the reference art (oracle.svg, a 12-frame capture),
            // which is laid out on a body 28 units across: a dark disc with ten
            // tendrils rooted on its rim, a gold ring, the flower-yellow body,
            // and one great eye in the middle. Every number below is that
            // drawing's, stated against its 28 and scaled by the radius,
            // because the oracle is one creature at every size -- ten tendrils
            // is its anatomy.
            //
            // The tendrils are the capture's motion fitted to a curve: each one
            // swings sideways off its own spoke on a sine, a little under one
            // radian each way, one period every seven and a half seconds, each a
            // steady step of phase behind the one before -- so the wave runs
            // round the body. A tendril swung hard over is also a longer one,
            // and it bends: its control point turns only 0.7 as far as its tip,
            // which is what curls it rather than pivoting a stick.
            constexpr double kArtRadius = 28.0;
            constexpr int kTendrils = 10;
            /// The capture's sway: ~0.85 radians of phase a second, against the
            /// walk clock's 4.5 (kMobWalkRadiansPerSecond) -- so a hurried,
            /// chasing oracle waves twice as fast.
            constexpr double kSwayPerWalkRadian = 0.19;
            constexpr double kSwayAmplitude = 0.9;
            constexpr double kSwayPhaseStep = 0.97;
            constexpr double kCurl = 0.7;
            /// Tip and control distances from the root: a base, plus a stretch
            /// per radian of sway.
            constexpr double kTipBase = 5.9;
            constexpr double kTipStretch = 2.9;
            constexpr double kControlBase = 4.4;
            constexpr double kControlStretch = 0.95;
            constexpr double kTendrilWidth = 5.0;
            constexpr double kRingRadius = 26.5;
            constexpr double kBodyRadius = 23.5;
            constexpr double kSocketRadius = 15.0;
            constexpr double kPupilRadius = 10.5;
            /// How far the pupil's centre travels: exactly the room between it
            /// and the socket, so it runs right up to the rim and never through.
            constexpr double kPupilTravel = kSocketRadius - kPupilRadius;
            constexpr double kSocketRim = 2.5;
            constexpr std::uint32_t kInk = 0x111111u;
            constexpr std::uint32_t kPupil = 0xEEEEEEu;

            const double radius = attr.radius;
            const double s = radius / kArtRadius;
            const auto circle = [&canvas](double r, std::uint32_t color, Vec2 at = {})
            {
                ui::setFill(canvas, color);
                canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y),
                                  static_cast<float>(r));
            };

            // The dark disc the tendrils grow from, and the tendrils: one path,
            // the points worked out on each spoke rather than rotating the
            // canvas between them, for the reason the cactus gives.
            circle(radius, kInk);
            const double phase = attr.animation * kSwayPerWalkRadian;
            ui::setStroke(canvas, kInk);
            roundStrokes(canvas, kTendrilWidth * s);
            canvas.beginPath();
            for (int i = 0; i < kTendrils; ++i)
            {
                const double spoke = kTau * i / kTendrils;
                const double sway = kSwayAmplitude * std::sin(phase + i * kSwayPhaseStep);
                const double stretch = std::fabs(sway);
                const Vec2 root = Vec2::fromAngle(spoke, radius);
                const Vec2 control =
                    root + Vec2::fromAngle(spoke + sway * kCurl,
                                           (kControlBase + kControlStretch * stretch) * s);
                const Vec2 tip =
                    root + Vec2::fromAngle(spoke + sway, (kTipBase + kTipStretch * stretch) * s);
                canvas.moveTo(static_cast<float>(root.x), static_cast<float>(root.y));
                canvas.quadraticCurveTo(static_cast<float>(control.x),
                                        static_cast<float>(control.y), static_cast<float>(tip.x),
                                        static_cast<float>(tip.y));
            }
            canvas.stroke();

            // Over the tendrils' roots: the gold ring, then the body. The ring
            // is the body colour's own outline shade -- gardn's 0.8 -- which for
            // the flower yellow is the reference's #CFBB50 to within a step.
            circle(kRingRadius * s, outlineOf(attr.baseColor));
            circle(kBodyRadius * s, attr.baseColor);

            // The eye. The pupil is placed by `gaze` and never leaves the
            // socket: an eased gaze cutting across between two bearings is
            // shorter than one, and a longer one is clamped. The rim goes on
            // LAST, over the pupil's edge, which is what seats it in the socket
            // rather than on top of it.
            Vec2 gaze = attr.gaze;
            if (gaze.lengthSq() > 1.0)
                gaze = gaze * (1.0 / gaze.length());
            circle(kSocketRadius * s, kInk);
            circle(kPupilRadius * s, kPupil, gaze * (kPupilTravel * s));
            ui::setStroke(canvas, kInk);
            canvas.setLineWidth(static_cast<float>(kSocketRim * s));
            canvas.strokeCircle(0.0f, 0.0f, static_cast<float>(kSocketRadius * s));
            break;
        }

        case MobArt::Trader:
        {
            // Built from the reference art (trader.svg, a 12-frame capture): a
            // player's flower -- the 26.5 ring, the 23.5 body, the eyes and the
            // resting smile, at exactly a player's proportions in its radius-25
            // art space -- sitting in a ring of twelve basic petals, 8.75
            // across, set 25 out and 30 degrees apart.
            //
            // The capture gets two things wrong, and neither is copied:
            //
            //   * It strokes every petal's WHOLE outline, so the seams where
            //     neighbouring petals overlap are drawn in grey across the
            //     white. The ring is one silhouette with a border on its outside
            //     only: each petal gives the outline just its OUTER arc, from
            //     where it crosses the petal behind it to where it crosses the
            //     one ahead, and the twelve arcs close into one path that is
            //     filled and stroked once.
            //   * Its pupils wander through their sockets and out of them. A
            //     trader's eyes are a flower's eyes (paintFlowerEyes), placed by
            //     `gaze` scaled to the flower's own eye travel.
            /// The ring's outer edge -- petal orbit plus petal radius -- which
            /// is the trader's body radius: the middle of its outline, as a
            /// mob's hitbox is.
            constexpr double kArtRadius = 33.75;
            constexpr int kPetals = 12;
            constexpr double kPetalOrbit = 25.0;
            constexpr double kPetalRadius = 8.75;
            /// The basic petal's own white and its #CFCFCF rim, three wide.
            constexpr double kPetalRim = 3.0;
            /// A player's face, as WorldRenderer::drawFace draws it at rest.
            constexpr double kFlowerRingRadius = 26.5;
            constexpr double kFlowerBodyRadius = 23.5;
            constexpr double kFlowerRestingMouth = 14.5;

            const double s = attr.radius / kArtRadius;
            canvas.save();
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // Where two neighbouring petals cross on the outside: on the line
            // halfway between their spokes, `cross` out from the middle. Each
            // petal's outer arc runs `sweep` either side of its own spoke,
            // measured about the petal's centre, which is exactly the arc from
            // one crossing to the next.
            const double half = kPi / kPetals;
            const double off = kPetalOrbit * std::sin(half);
            const double cross =
                kPetalOrbit * std::cos(half) + std::sqrt(kPetalRadius * kPetalRadius - off * off);
            const double sweep =
                std::atan2(cross * std::sin(half), cross * std::cos(half) - kPetalOrbit);
            canvas.beginPath();
            for (int i = 0; i < kPetals; ++i)
            {
                const double spoke = kTau * i / kPetals;
                const Vec2 at = Vec2::fromAngle(spoke, kPetalOrbit);
                canvas.arc(static_cast<float>(at.x), static_cast<float>(at.y),
                           static_cast<float>(kPetalRadius), static_cast<float>(spoke - sweep),
                           static_cast<float>(spoke + sweep), false);
            }
            canvas.closePath();
            ui::setFill(canvas, 0xFFFFFFu);
            canvas.fill();
            // Round, so the stroke's inside turns each notch the way a stroke
            // round the union of twelve discs would, rather than spiking into
            // the white.
            ui::setStroke(canvas, 0xCFCFCFu);
            canvas.setLineWidth(static_cast<float>(kPetalRim));
            canvas.setLineJoin("round");
            canvas.stroke();

            // The flower: its ring in the body colour's outline shade, the
            // body, the eyes where it is looking, and the smile a player wears
            // at rest.
            ui::setFill(canvas, outlineOf(attr.baseColor));
            canvas.fillCircle(0.0f, 0.0f, static_cast<float>(kFlowerRingRadius));
            ui::setFill(canvas, attr.baseColor);
            canvas.fillCircle(0.0f, 0.0f, static_cast<float>(kFlowerBodyRadius));

            Vec2 gaze = attr.gaze;
            if (gaze.lengthSq() > 1.0)
                gaze = gaze * (1.0 / gaze.length());
            paintFlowerEyes(canvas, gaze.x * kFlowerEyeTravelX, gaze.y * kFlowerEyeTravelY);

            ui::setStroke(canvas, 0x222222u);
            canvas.setLineWidth(1.5f);
            canvas.setLineCap("round");
            canvas.beginPath();
            canvas.moveTo(-6.0f, 10.0f);
            canvas.quadraticCurveTo(0.0f, static_cast<float>(kFlowerRestingMouth), 6.0f, 10.0f);
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::Ladybug:
        case MobArt::LadybugDark:
        case MobArt::LadybugShiny:
        {
            // gardn's ladybug, which scales itself to radius / 30. Its spots are
            // scattered from a SeedGenerator seeded off the mob's id: one to
            // seven of them, clipped to the shell.
            const bool dark = art == MobArt::LadybugDark;
            const std::uint32_t own = dark                          ? 0x962921u
                                      : art == MobArt::LadybugShiny ? 0xEBEB34u
                                                                    : 0xEB4034u;
            const std::uint32_t base = bodyColor(attr, own);
            static const Path2D shell = []
            {
                Path2D path;
                path.moveTo(24.760068893432617f, 16.939273834228516f);
                path.quadraticCurveTo(17.74359130859375f, 27.195226669311523f, 5.530136585235596f,
                                      29.485883712768555f);
                path.quadraticCurveTo(-6.683317184448242f, 31.77654457092285f,
                                      -16.939273834228516f, 24.760068893432617f);
                path.quadraticCurveTo(-27.195226669311523f, 17.74359130859375f,
                                      -29.485883712768555f, 5.530136585235596f);
                path.quadraticCurveTo(-31.77654457092285f, -6.683317184448242f,
                                      -24.760068893432617f, -16.939273834228516f);
                path.quadraticCurveTo(-17.74359130859375f, -27.195226669311523f,
                                      -5.530136585235596f, -29.485883712768555f);
                path.quadraticCurveTo(6.683317184448242f, -31.77654457092285f,
                                      16.939273834228516f, -24.760068893432617f);
                path.quadraticCurveTo(19.241104125976562f, -23.185302734375f,
                                      21.213199615478516f, -21.213205337524414f);
                path.quadraticCurveTo(23.1852970123291f, -19.241111755371094f,
                                      24.76006507873535f, -16.939281463623047f);
                path.quadraticCurveTo(10.0f, 0.0f, 24.760068893432617f, 16.939273834228516f);
                return path;
            }();
            // The rim: the shell's outline 3.5 out, and back round 3.5 in.
            static const Path2D rim = []
            {
                Path2D path;
                path.moveTo(27.64874267578125f, 18.915523529052734f);
                path.quadraticCurveTo(19.813682556152344f, 30.36800765991211f, 6.175320625305176f,
                                      32.925907135009766f);
                path.quadraticCurveTo(-7.463029861450195f, 35.48381042480469f, -18.91551971435547f,
                                      27.648746490478516f);
                path.quadraticCurveTo(-30.36800765991211f, 19.813682556152344f,
                                      -32.925907135009766f, 6.175320625305176f);
                path.quadraticCurveTo(-35.48381042480469f, -7.463029861450195f,
                                      -27.648746490478516f, -18.91551971435547f);
                path.quadraticCurveTo(-19.813682556152344f, -30.36800765991211f,
                                      -6.175320625305176f, -32.925907135009766f);
                path.quadraticCurveTo(7.463029861450195f, -35.48381042480469f, 18.91551971435547f,
                                      -27.648746490478516f);
                path.quadraticCurveTo(24.10110092163086f, -24.101102828979492f,
                                      27.648740768432617f, -18.915529251098633f);
                path.quadraticCurveTo(28.323867797851562f, -17.928699493408203f,
                                      28.25410270690918f, -16.73506736755371f);
                path.quadraticCurveTo(28.184337615966797f, -15.541434288024902f,
                                      27.398849487304688f, -14.639973640441895f);
                path.quadraticCurveTo(14.642288208007812f, 0.0f, 27.398853302001953f,
                                      14.639965057373047f);
                path.quadraticCurveTo(28.184343338012695f, 15.541427612304688f,
                                      28.254106521606445f, 16.735061645507812f);
                path.quadraticCurveTo(28.323869705200195f, 17.928693771362305f,
                                      27.64874267578125f, 18.9155216217041f);
                path.lineTo(27.64874267578125f, 18.915523529052734f);
                path.moveTo(21.871395111083984f, 14.963025093078613f);
                path.lineTo(24.760068893432617f, 16.939273834228516f);
                path.lineTo(22.12128448486328f, 19.238582611083984f);
                path.quadraticCurveTo(5.3577117919921875f, 0.0f, 22.121280670166016f,
                                      -19.238590240478516f);
                path.lineTo(24.76006507873535f, -16.939281463623047f);
                path.lineTo(21.871389389038086f, -14.963033676147461f);
                path.quadraticCurveTo(19.065046310424805f, -19.0650577545166f, 14.96302318572998f,
                                      -21.871395111083984f);
                path.quadraticCurveTo(5.903592586517334f, -28.06928253173828f,
                                      -4.884955406188965f, -26.045866012573242f);
                path.quadraticCurveTo(-15.673511505126953f, -24.022449493408203f,
                                      -21.871395111083984f, -14.96302318572998f);
                path.quadraticCurveTo(-28.06928253173828f, -5.903592586517334f,
                                      -26.045866012573242f, 4.884955406188965f);
                path.quadraticCurveTo(-24.022449493408203f, 15.673511505126953f,
                                      -14.96302318572998f, 21.871395111083984f);
                path.quadraticCurveTo(-5.903592586517334f, 28.06928253173828f, 4.884955406188965f,
                                      26.045866012573242f);
                path.quadraticCurveTo(15.673511505126953f, 24.022449493408203f,
                                      21.871395111083984f, 14.963025093078613f);
                return path;
            }();

            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            ui::setFill(canvas, 0x111111u);
            canvas.beginPath();
            canvas.arc(15.0f, 0.0f, 18.5f, 0.0f, static_cast<float>(kTau));
            canvas.fill();

            ui::setFill(canvas, base);
            canvas.fill(shell);
            canvas.save();
            canvas.clip(shell);
            ui::setFill(canvas, dark ? ui::shade(base, 1.2) : 0x111111u);
            SeedGenerator gen(attr.seed * 374572u + 46237u);
            const auto count = static_cast<std::uint32_t>(1 + gen.next() * 7);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                const double x = gen.binext() * 30;
                const double y = gen.binext() * 30;
                const double r = 4 + gen.next() * 5;
                canvas.beginPath();
                canvas.arc(static_cast<float>(x), static_cast<float>(y), static_cast<float>(r),
                           0.0f, static_cast<float>(kTau));
                canvas.fill();
            }
            canvas.restore();

            ui::setFill(canvas, outlineOf(base));
            canvas.fill(rim);

            canvas.restore();
            break;
        }

        case MobArt::Bee:
        {
            // gardn's bee, drawn for its radius of 20.
            const std::uint32_t base = bodyColor(attr, 0xFFE763u);
            canvas.save();
            const double s = attr.radius / 20.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 5.0);
            ui::setFill(canvas, 0x333333u);
            ui::setStroke(canvas, 0x292929u);
            canvas.beginPath();
            canvas.moveTo(-25.0f, 9.0f);
            canvas.lineTo(-37.0f, 0.0f);
            canvas.lineTo(-25.0f, -9.0f);
            canvas.fill();
            canvas.stroke();

            ui::setFill(canvas, base);
            canvas.beginPath();
            canvas.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.save();
            canvas.clip();
            ui::setFill(canvas, 0x333333u);
            canvas.fillRect(-30.0f, -20.0f, 10.0f, 40.0f);
            canvas.fillRect(-10.0f, -20.0f, 10.0f, 40.0f);
            canvas.fillRect(10.0f, -20.0f, 10.0f, 40.0f);
            canvas.restore();

            ui::setStroke(canvas, outlineOf(base));
            canvas.beginPath();
            canvas.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
            canvas.stroke();
            ui::setStroke(canvas, 0x333333u);
            ui::setFill(canvas, 0x333333u);
            canvas.setLineWidth(3.0f);
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.beginPath();
                canvas.moveTo(25.0f, 5.0f * side);
                canvas.quadraticCurveTo(35.0f, 5.0f * side, 40.0f, 15.0f * side);
                canvas.stroke();
                canvas.beginPath();
                canvas.arc(40.0f, 15.0f * side, 5.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            }

            canvas.restore();
            break;
        }

        case MobArt::AntBaby:
        case MobArt::AntWorker:
        case MobArt::AntSoldier:
        case MobArt::FireAntBaby:
        case MobArt::FireAntWorker:
        case MobArt::FireAntSoldier:
        {
            // gardn's ants, drawn for its radii: 14 for the baby, 19 for the
            // rest. A head with two mandibles twitching on gardn's phase; a
            // worker adds an abdomen, a soldier wings. gardn's fire ant is its
            // soldier in rust; the fire ant's baby and worker, which gardn
            // lacks, are its baby and worker in the same rust.
            const bool fire = art == MobArt::FireAntBaby || art == MobArt::FireAntWorker ||
                              art == MobArt::FireAntSoldier;
            const std::uint32_t base = bodyColor(attr, fire ? 0xA82A00u : 0x555555u);
            const bool baby = art == MobArt::AntBaby || art == MobArt::FireAntBaby;
            const bool winged =
                !baby && art != MobArt::AntWorker && art != MobArt::FireAntWorker;
            const double a = std::sin(gardnPhase(attr));
            const float head = baby ? 0.0f : 4.0f;

            canvas.save();
            const double s = attr.radius / (baby ? 14.0 : 19.0);
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);

            if (!baby)
            {
                ui::setFill(canvas, base);
                ui::setStroke(canvas, outlineOf(base));
                canvas.beginPath();
                canvas.arc(-12.0f, 0.0f, 10.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
                canvas.stroke();
            }
            if (winged)
            {
                ui::setFill(canvas, 0xEEEEEEu, 128.0 / 255.0);
                for (const double side : {-1.0, 1.0})
                {
                    canvas.save();
                    canvas.rotate(static_cast<float>(-side * 0.1 * a));
                    canvas.translate(-11.0f, static_cast<float>(8.0 * side));
                    canvas.rotate(static_cast<float>(-side * 0.1 * kPi));
                    canvas.beginPath();
                    canvas.ellipse(0.0f, 0.0f, 15.0f, 7.0f, 0.0f, 0.0f, static_cast<float>(kTau));
                    canvas.fill();
                    canvas.restore();
                }
            }

            ui::setStroke(canvas, 0x292929u);
            canvas.beginPath();
            canvas.moveTo(head, -7.0f);
            canvas.quadraticCurveTo(head + 11.0f, static_cast<float>(-10.0 + a), head + 22.0f,
                                    static_cast<float>(-5.0 + a));
            canvas.moveTo(head, 7.0f);
            canvas.quadraticCurveTo(head + 11.0f, static_cast<float>(10.0 - a), head + 22.0f,
                                    static_cast<float>(5.0 - a));
            canvas.stroke();

            ui::setFill(canvas, base);
            ui::setStroke(canvas, outlineOf(base));
            canvas.beginPath();
            canvas.arc(head, 0.0f, 14.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::AntQueen:
        {
            // gardn's queen, drawn for its radius of 40. gardn paints the
            // thorax's ring in the body colour, so only the abdomen and the head
            // wear one. gardn's queen never summons, so it has no
            // SET_BASE_COLOR: a summoned one is its ants' rule, the body
            // yellow and the rings that yellow's outline.
            const std::uint32_t body = bodyColor(attr, 0x555555u);
            const std::uint32_t ring = rimColor(attr, 0x454545u);
            const double a = std::sin(gardnPhase(attr));
            canvas.save();
            const double s = attr.radius / 40.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            const auto disc = [&canvas](std::uint32_t color, float x, float r)
            {
                ui::setFill(canvas, color);
                canvas.beginPath();
                canvas.arc(x, 0.0f, r, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            };
            disc(ring, -25.0f, 33.5f);
            disc(body, -25.0f, 26.5f);
            disc(body, 0.0f, 28.5f);
            disc(body, 0.0f, 21.5f);

            ui::setFill(canvas, 0xEEEEEEu, 127.0 / 255.0);
            for (const double side : {-1.0, 1.0})
            {
                canvas.save();
                canvas.rotate(static_cast<float>(-side * a * 0.1));
                canvas.beginPath();
                canvas.ellipse(-14.0f, static_cast<float>(16.0 * side), 30.0f, 14.0f,
                               static_cast<float>(-side * kPi / 10.0), 0.0f,
                               static_cast<float>(kTau));
                canvas.fill();
                canvas.restore();
            }

            ui::setStroke(canvas, 0x292929u);
            roundStrokes(canvas, 7.0);
            canvas.beginPath();
            canvas.moveTo(25.0f, -10.5f);
            canvas.quadraticCurveTo(41.5f, static_cast<float>(-15.0 + 2.0 * a), 58.0f,
                                    static_cast<float>(-7.5 + 2.0 * a));
            canvas.moveTo(25.0f, 10.5f);
            canvas.quadraticCurveTo(41.5f, static_cast<float>(15.0 - 2.0 * a), 58.0f,
                                    static_cast<float>(7.5 - 2.0 * a));
            canvas.stroke();

            disc(ring, 25.0f, 24.5f);
            disc(body, 25.0f, 17.5f);

            canvas.restore();
            break;
        }

        case MobArt::AntHole:
        case MobArt::FireAntBurrow:
        {
            // gardn's ant hole and ant burrow: three discs at the full radius,
            // two thirds and one third of it, each a darker earth.
            const std::uint32_t base =
                bodyColor(attr, art == MobArt::FireAntBurrow ? 0xB52D00u : 0xB58500u);
            const auto disc = [&canvas](std::uint32_t color, double r)
            {
                ui::setFill(canvas, color);
                canvas.beginPath();
                canvas.arc(0.0f, 0.0f, static_cast<float>(r), 0.0f, static_cast<float>(kTau));
                canvas.fill();
            };
            disc(base, attr.radius);
            disc(outlineOf(base), attr.radius * 2 / 3);
            disc(ui::shade(base, 0.6), attr.radius / 3);
            break;
        }

        case MobArt::Beetle:
        {
            // gardn's beetle, which scales itself to radius / 35: two mandibles
            // pinching a tenth of a radian on gardn's phase, a shell inside a
            // ring of its own 0.8 shade, a seam and six dimples.
            const std::uint32_t base = bodyColor(attr, 0x905DB0u);
            const double a = std::sin(gardnPhase(attr));
            canvas.save();
            const double s = attr.radius / 35.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            ui::setFill(canvas, 0x333333u);
            ui::setStroke(canvas, 0x333333u);
            roundStrokes(canvas, 7.0);
            for (const double side : {1.0, -1.0})
            {
                canvas.save();
                canvas.translate(35.0f, 0.0f);
                canvas.rotate(static_cast<float>(-side * 0.1 * a));
                canvas.beginPath();
                canvas.moveTo(-10.0f, static_cast<float>(15.0 * side));
                canvas.quadraticCurveTo(15.0f, static_cast<float>(30.0 * side), 35.0f,
                                        static_cast<float>(15.0 * side));
                canvas.quadraticCurveTo(15.0f, static_cast<float>(20.0 * side), -10.0f,
                                        static_cast<float>(5.0 * side));
                canvas.lineTo(-10.0f, static_cast<float>(15.0 * side));
                canvas.fill();
                canvas.stroke();
                canvas.restore();
            }

            ui::setFill(canvas, base);
            canvas.beginPath();
            canvas.moveTo(0.0f, -30.0f);
            canvas.quadraticCurveTo(40.0f, -30.0f, 40.0f, 0.0f);
            canvas.quadraticCurveTo(40.0f, 30.0f, 0.0f, 30.0f);
            canvas.quadraticCurveTo(-40.0f, 30.0f, -40.0f, 0.0f);
            canvas.quadraticCurveTo(-40.0f, -30.0f, 0.0f, -30.0f);
            canvas.fill();

            const std::uint32_t mark = outlineOf(base);
            ui::setFill(canvas, mark);
            canvas.beginPath();
            canvas.moveTo(0.0f, -33.5f);
            canvas.quadraticCurveTo(43.5f, -33.5f, 43.5f, 0.0f);
            canvas.quadraticCurveTo(43.5f, 33.5f, 0.0f, 33.5f);
            canvas.quadraticCurveTo(-43.5f, 33.5f, -43.5f, 0.0f);
            canvas.quadraticCurveTo(-43.5f, -33.5f, 0.0f, -33.5f);
            canvas.moveTo(0.0f, -26.5f);
            canvas.quadraticCurveTo(-36.5f, -26.5f, -36.5f, 0.0f);
            canvas.quadraticCurveTo(-36.5f, 26.5f, 0.0f, 26.5f);
            canvas.quadraticCurveTo(36.5f, 26.5f, 36.5f, 0.0f);
            canvas.quadraticCurveTo(36.5f, -26.5f, 0.0f, -26.5f);
            canvas.fill("evenodd");

            ui::setStroke(canvas, mark);
            canvas.beginPath();
            canvas.moveTo(-20.0f, 0.0f);
            canvas.quadraticCurveTo(0.0f, -3.0f, 20.0f, 0.0f);
            canvas.stroke();

            canvas.beginPath();
            for (const auto &d : {std::pair<float, float>{-17, -12}, {-17, 12}, {0, -15}, {0, 15}, {17, -12}, {17, 12}})
            {
                canvas.moveTo(d.first + 5.0f, d.second);
                canvas.arc(d.first, d.second, 5.0f, 0.0f, static_cast<float>(kTau));
            }
            canvas.fill("evenodd");

            canvas.restore();
            break;
        }

        case MobArt::BeetleHel:
        {
            // gardn has no hel beetle, so it is florr's, drawn for a radius of
            // 40: a shell with a bite taken out of its nose, and five teeth set
            // on an arc behind the bite showing through it, each creeping in
            // and out on its own phase. Seam and dimples in 0.9 of the shell.
            const std::uint32_t base = bodyColor(attr, 0xAD1717u);
            static const Path2D seam = svgPathData("M-20 0Q0 -3 20 0");
            // florr subtracts "M33-22Q19 0 34 23L46 23 46-22Z" -- the bite --
            // from the shell "M0-30Q40-30 40 0 40 30 0 30-40 30-40 0-40-30
            // 0-30Z", then fills the result and outlines THAT shape. The canvas
            // has no path arithmetic, so the shape is rebuilt from the two
            // contours: the shell's front quads are cut where the bite's edge
            // crosses them, and the bite's edge between those points closes it.
            static const Path2D bitten = []
            {
                const Pt top{0, -30}, nose{40, 0}, bottom{0, 30}, tail{-40, 0};
                const Pt cUpper{40, -30}, cLower{40, 30}, cLowerBack{-40, 30},
                    cUpperBack{-40, -30};
                const Pt b0{33, -22}, bc{19, 0}, b2{34, 23};
                const auto shellFrontX = [&](double y)
                {
                    return y < 0
                               ? quadAt(top, cUpper, nose, quadParamAtY(top, cUpper, nose, y)).x
                               : quadAt(nose, cLower, bottom,
                                        quadParamAtY(nose, cLower, bottom, y))
                                     .x;
                };
                const auto crossing = [&](double lo, double hi)
                {
                    const auto inside = [&](double t)
                    {
                        const Pt p = quadAt(b0, bc, b2, t);
                        return p.x < shellFrontX(p.y);
                    };
                    const bool loInside = inside(lo);
                    for (int i = 0; i < 60; ++i)
                    {
                        const double mid = 0.5 * (lo + hi);
                        if (inside(mid) == loInside)
                            lo = mid;
                        else
                            hi = mid;
                    }
                    return 0.5 * (lo + hi);
                };
                const double s0 = crossing(0.0, 0.5);
                const double s1 = crossing(0.5, 1.0);
                const Pt enter = quadAt(b0, bc, b2, s0);
                const Pt leave = quadAt(b0, bc, b2, s1);
                const double tUpper = quadParamAtY(top, cUpper, nose, enter.y);
                const double tLower = quadParamAtY(nose, cLower, bottom, leave.y);

                const auto f = [](double v)
                { return static_cast<float>(v); };
                Path2D path;
                path.moveTo(f(top.x), f(top.y));
                const Pt c0 = quadControl(top, cUpper, nose, 0.0, tUpper);
                path.quadraticCurveTo(f(c0.x), f(c0.y), f(enter.x), f(enter.y));
                const Pt c1 = quadControl(b0, bc, b2, s0, s1);
                path.quadraticCurveTo(f(c1.x), f(c1.y), f(leave.x), f(leave.y));
                const Pt c2 = quadControl(nose, cLower, bottom, tLower, 1.0);
                path.quadraticCurveTo(f(c2.x), f(c2.y), f(bottom.x), f(bottom.y));
                path.quadraticCurveTo(f(cLowerBack.x), f(cLowerBack.y), f(tail.x), f(tail.y));
                path.quadraticCurveTo(f(cUpperBack.x), f(cUpperBack.y), f(top.x), f(top.y));
                path.closePath();
                return path;
            }();

            canvas.save();
            const double s = attr.radius / 40.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // Rooted 0.45 rad apart on a circle of radius 40 about (65, 0), each
            // a sliver 0.16 rad wide; the phase steps 0.3 per ms and half a unit
            // more per ms of being locked on.
            const double phase = 0.3 * attr.clockMs + 0.5 * attr.aggroMs;
            ui::setFill(canvas, 0x1F1F1Fu);
            ui::setStroke(canvas, 0x1F1F1Fu);
            roundStrokes(canvas, 2.0);
            constexpr double kCentreX = 65.0;
            constexpr double kArc = 40.0;
            for (int i = 0; i < 5; ++i)
            {
                const double at = (i * 0.25 - 0.5) * 2.0 * 0.45;
                const double a0 = at + 0.08, a1 = at - 0.08;
                const Pt root0{kCentreX - kArc * std::cos(a0), -kArc * std::sin(a0)};
                const Pt root1{kCentreX - kArc * std::cos(a1), -kArc * std::sin(a1)};
                const double reach = 0.65 + std::sin(phase * 0.015 + 2.0 * i) * 0.04;
                const Pt mid{(root0.x + root1.x) * 0.5, (root0.y + root1.y) * 0.5};
                const Pt tip{kCentreX + (mid.x - kCentreX) * reach, mid.y * reach};
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(root0.x), static_cast<float>(root0.y));
                canvas.lineTo(static_cast<float>(root1.x), static_cast<float>(root1.y));
                canvas.lineTo(static_cast<float>(tip.x), static_cast<float>(tip.y));
                canvas.closePath();
                canvas.fill();
                canvas.stroke();
            }

            ui::setFill(canvas, base);
            canvas.fill(bitten);
            const std::uint32_t mark = shadeOf(base, 0.9);
            ui::setStroke(canvas, mark);
            roundStrokes(canvas, 7.0);
            canvas.stroke(bitten);

            canvas.stroke(seam);
            ui::setFill(canvas, mark);
            constexpr float kDimples[6][2] = {{-17, -12}, {-17, 12}, {0, -15}, {0, 15}, {17, -12}, {17, 12}};
            for (const auto &d : kDimples)
            {
                canvas.beginPath();
                canvas.arc(d[0], d[1], 5.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            }

            canvas.restore();
            break;
        }

        case MobArt::Hornet:
        {
            // gardn's hornet, which scales itself to radius / 30: a sting, three
            // bands clipped to the body, a rim, and two flat feelers. gardn fills
            // the feelers in whatever fill was in force after the bands' clip
            // was undone -- the body's yellow -- and outlines them in black.
            //
            // The sting is drawn only in a picture. In the world it IS the
            // loaded missile, which the world renderer draws on the tail from
            // the shot's own size and reload (WorldRenderer::drawLoadedSting),
            // so it can leave and grow back.
            const std::uint32_t base = bodyColor(attr, 0xFFD363u);
            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 5.0);

            if (!attr.inWorld)
            {
                ui::setFill(canvas, 0x333333u);
                ui::setStroke(canvas, 0x292929u);
                canvas.beginPath();
                canvas.moveTo(-25.0f, -6.0f);
                canvas.lineTo(-47.0f, 0.0f);
                canvas.lineTo(-25.0f, 6.0f);
                canvas.fill();
                canvas.stroke();
            }

            ui::setFill(canvas, base);
            canvas.beginPath();
            canvas.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.save();
            canvas.clip();
            ui::setFill(canvas, 0x333333u);
            canvas.fillRect(-30.0f, -20.0f, 10.0f, 40.0f);
            canvas.fillRect(-10.0f, -20.0f, 10.0f, 40.0f);
            canvas.fillRect(10.0f, -20.0f, 10.0f, 40.0f);
            canvas.restore();

            ui::setStroke(canvas, outlineOf(base));
            canvas.beginPath();
            canvas.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
            canvas.stroke();

            ui::setStroke(canvas, 0x333333u);
            canvas.setLineWidth(3.0f);
            canvas.beginPath();
            canvas.moveTo(25.0f, 5.0f);
            canvas.quadraticCurveTo(40.0f, 10.0f, 50.0f, 15.0f);
            canvas.quadraticCurveTo(40.0f, 5.0f, 25.0f, 5.0f);
            canvas.moveTo(25.0f, -5.0f);
            canvas.quadraticCurveTo(40.0f, -10.0f, 50.0f, -15.0f);
            canvas.quadraticCurveTo(40.0f, -5.0f, 25.0f, -5.0f);
            canvas.fill("evenodd");
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::Wasp:
        {
            // gardn has no wasp, so it is florr's: drawn for a radius of 30. A
            // sting, two amber bands bowed back at the middle cut to the body,
            // a rim, and a pair of flat, swept feelers. florr flicks those a
            // fifth of a radian each way on the clock while the wasp is worked
            // up; this one holds them still.
            //
            // florr enlarges it by 1.3 on top, as it does the hornet. Here that
            // lives in mobs.json's visual_scale for both, as the hornet's must
            // (gardn's painter has no 1.3), so the same numbers draw the two
            // the same size.
            static const Path2D body = []
            {
                Path2D oval;
                oval.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
                return oval;
            }();
            static const Path2D sting = svgPathData("M11 0-11-10-11 10Z");
            static const Path2D feeler = svgPathData("M0 0Q15 5 33 14 15 0 0 0Z");
            static const Path2D stripes = []
            {
                Path2D bands;
                const auto band = [&bands](float left, float width)
                {
                    const float right = left + width;
                    bands.moveTo(left, -20.0f);
                    bands.lineTo(right, -20.0f);
                    bands.quadraticCurveTo(right - 10.0f, 0.0f, right, 20.0f);
                    bands.lineTo(left, 20.0f);
                    bands.quadraticCurveTo(left - 10.0f, 0.0f, left, -20.0f);
                    bands.closePath();
                };
                band(5.0f, 10.0f);
                band(-15.0f, 15.0f);
                return bands;
            }();

            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 5.0);

            // florr draws the sting only when the mob has no world entity --
            // in the world the loaded missile is drawn on the tail by the
            // world renderer instead, so it can leave and grow back. See the
            // hornet.
            if (!attr.inWorld)
            {
                ui::setFill(canvas, 0x333333u);
                ui::setStroke(canvas, 0x333333u);
                canvas.save();
                canvas.translate(-36.0f, 0.0f);
                canvas.rotate(static_cast<float>(kPi));
                canvas.fill(sting);
                canvas.stroke(sting);
                canvas.restore();
            }

            ui::setFill(canvas, bodyColor(attr, 0xC8803Cu));
            canvas.fill(body);
            canvas.save();
            canvas.clip(body);
            ui::setFill(canvas, 0x333333u);
            canvas.fill(stripes);
            canvas.restore();
            ui::setStroke(canvas, rimColor(attr, 0xB77334u));
            canvas.stroke(body);

            ui::setFill(canvas, 0x333333u);
            ui::setStroke(canvas, 0x333333u);
            canvas.setLineWidth(3.0f);
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.save();
                canvas.scale(1.0f, side);
                canvas.translate(25.0f, 5.0f);
                canvas.fill(feeler);
                canvas.stroke(feeler);
                canvas.restore();
            }
            canvas.restore();
            break;
        }

        case MobArt::WaspHel:
        {
            // gardn has no hel wasp, so it is florr's (wasp_hel, mob 61), drawn
            // for a radius of 30 like the wasp: the wasp's oval with a round
            // bite out of its nose, five fangs set in the bite showing through
            // it, three straight #1F1F1F bands, a rim in the body's 0.9 shade
            // round the whole oval -- bite and all -- and the wasp's two
            // feelers.
            //
            // It carries its volley of five missiles fanned on its tail, as
            // the wasp carries its one, but not drawn here: they are the
            // missile's own artwork, which only the sprites can draw. In the
            // world WorldRenderer::drawLoadedSting draws them, at each shot's
            // own size and muzzle, so they can leave and grow back; in a
            // picture SpriteCache::drawLoadedVolley does.
            //
            // florr draws the body 1.3 times its radius, as it does the
            // wasp's; that lives in mobs.json's visual_scale, as the wasp's
            // does, so the numbers below are florr's with the 1.3 taken out.
            static const Path2D oval = []
            {
                Path2D path;
                path.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
                return path;
            }();
            // florr subtracts "M30-20A1 1 0 0030 20L44 20 44-20Z" -- a half
            // disc of 20 about (30, 0) reaching back to x = 10, and the box
            // ahead of it -- from the oval. Filled even-odd inside a clip to
            // the oval, the two contours leave exactly that difference.
            static const Path2D bitten = []
            {
                Path2D path;
                path.ellipse(0.0f, 0.0f, 30.0f, 20.0f, 0.0f, 0.0f, static_cast<float>(kTau));
                path.addPath(svgPathData("M30-20A1 1 0 0030 20L44 20 44-20Z"));
                return path;
            }();
            static const Path2D stripes =
                svgPathData("M10-20 20-20 20 20 10 20Z"
                            "M-10-20 0-20 0 20-10 20Z"
                            "M-30-20-20-20-20 20-30 20Z");
            static const Path2D fang = svgPathData("M11 0-11-6-11 6Z");
            static const Path2D feeler = svgPathData("M0 0Q15 5 25 10 15 0 0 0Z");

            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // --- fangs -----------------------------------------------------
            // Placed in florr's unenlarged units: where each sits and how far
            // it is turned, each scaled to 4/11 with a width-5 outline of its
            // own colour.
            constexpr double kFangs[5][3] = {
                {28.0, -16.0, 0.3}, {22.0, -9.0, -0.1}, {20.0, 2.0, 0.2},
                {24.0, 12.0, -0.4}, {28.0, 18.0, 0.1},
            };
            ui::setFill(canvas, 0x1F1F1Fu);
            ui::setStroke(canvas, 0x1F1F1Fu);
            roundStrokes(canvas, 5.0);
            for (const auto &f : kFangs)
            {
                canvas.save();
                canvas.scale(static_cast<float>(1.0 / 1.3), static_cast<float>(1.0 / 1.3));
                canvas.translate(static_cast<float>(f[0]), static_cast<float>(f[1]));
                canvas.rotate(static_cast<float>(f[2]));
                canvas.scale(static_cast<float>(4.0 / 11.0), static_cast<float>(4.0 / 11.0));
                canvas.fill(fang);
                canvas.stroke(fang);
                canvas.restore();
            }

            // --- body ------------------------------------------------------
            canvas.save();
            canvas.clip(oval);
            const std::uint32_t base = bodyColor(attr, 0xAD1717u);
            ui::setFill(canvas, base);
            canvas.fill(bitten, "evenodd");
            ui::setFill(canvas, 0x1F1F1Fu);
            canvas.fill(stripes);
            canvas.restore();
            ui::setStroke(canvas, shadeOf(base, 0.9));
            roundStrokes(canvas, 5.0);
            canvas.stroke(oval);

            // --- feelers ---------------------------------------------------
            ui::setStroke(canvas, 0x000000u);
            canvas.setLineWidth(3.0f);
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.save();
                canvas.translate(25.0f, 5.0f * side);
                canvas.scale(1.0f, side);
                canvas.stroke(feeler);
                canvas.restore();
            }
            canvas.restore();
            break;
        }

        case MobArt::Centipede:
        case MobArt::CentipedeBody:
        case MobArt::CentipedeEvil:
        case MobArt::CentipedeEvilBody:
        case MobArt::CentipedeDesert:
        case MobArt::CentipedeDesertBody:
        case MobArt::CentipedeHel:
        case MobArt::CentipedeHelBody:
        {
            // gardn's centipedes, drawn for their radius of 35: a dark foot
            // either side, the body ringed in its 0.8 shade, and on a head two
            // antennae, each a stalk ending in a bead.
            //
            // gardn has no hel centipede, so it is florr's (centipede_hel and
            // its body, mobs 59 and 60), drawn the same way for the same
            // radius: #1F1F1F feet, an #AD1717 body ringed in its 0.9 shade,
            // and no antennae -- florr cuts both beads away, so its head
            // looks just like a body segment.
            const bool hel = art == MobArt::CentipedeHel || art == MobArt::CentipedeHelBody;
            const bool head = art == MobArt::Centipede || art == MobArt::CentipedeEvil ||
                              art == MobArt::CentipedeDesert;
            const std::uint32_t own =
                art == MobArt::CentipedeEvil || art == MobArt::CentipedeEvilBody ? 0x905DB0u
                : art == MobArt::CentipedeDesert || art == MobArt::CentipedeDesertBody
                    ? 0xD4C66Eu
                    : hel ? 0xAD1717u : 0x8AC255u;
            const std::uint32_t base = bodyColor(attr, own);

            canvas.save();
            const double s = attr.radius / 35.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);

            ui::setFill(canvas, hel ? 0x1F1F1Fu : 0x333333u);
            for (const float y : {-30.0f, 30.0f})
            {
                canvas.beginPath();
                canvas.arc(0.0f, y, 15.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            }

            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 35.0f, 0.0f, static_cast<float>(kTau));
            ui::setFill(canvas, base);
            canvas.fill();
            ui::setStroke(canvas, hel ? shadeOf(base, 0.9) : outlineOf(base));
            canvas.stroke();

            if (head)
            {
                ui::setStroke(canvas, 0x333333u);
                ui::setFill(canvas, 0x333333u);
                canvas.setLineWidth(3.0f);
                for (const float side : {-1.0f, 1.0f})
                {
                    canvas.beginPath();
                    canvas.moveTo(25.0f, 10.0f * side);
                    canvas.quadraticCurveTo(45.0f, 10.0f * side, 55.0f, 30.0f * side);
                    canvas.stroke();
                    canvas.beginPath();
                    canvas.arc(55.0f, 30.0f * side, 5.0f, 0.0f, static_cast<float>(kTau));
                    canvas.fill();
                }
            }
            canvas.restore();
            break;
        }

        case MobArt::Bubble:
        {
            // Drawn for a radius of 12: a white ring, a white disc just inside
            // it, and a glint up and to the right -- all translucent, so it is
            // the ground showing through that colours it. florr scales the
            // renderer's opacity to 0.7 for the ring and halves it again for the
            // disc and the glint, and the paint takes each as a byte. Nothing on
            // it moves.
            canvas.save();
            const double s = attr.radius / 12.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            ui::setStroke(canvas, 0xFFFFFFu, 178.0 / 255.0);
            canvas.setLineWidth(1.0f);
            canvas.strokeCircle(0.0f, 0.0f, 12.0f);

            // The glint is its own fill over the disc, so it shows twice as
            // white.
            ui::setFill(canvas, 0xFFFFFFu, 89.0 / 255.0);
            canvas.fillCircle(0.0f, 0.0f, 11.5f);
            canvas.fillCircle(4.0f, -4.0f, 3.0f);

            canvas.restore();
            break;
        }

        case MobArt::BumbleBee:
        {
            // Drawn for a radius of 27.5: the bee's plan on a rounder body, no
            // sting, and a golden rim. Its bands are plain rectangles the full
            // height of the body, trimmed to it by a clip. Nothing on it moves.
            static const Path2D body = []
            {
                Path2D oval;
                oval.ellipse(0.0f, 0.0f, 30.0f, 25.0f, 0.0f, 0.0f, static_cast<float>(kTau));
                return oval;
            }();
            canvas.save();
            const double s = attr.radius / 27.5;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 5.0);

            ui::setFill(canvas, bodyColor(attr, 0xFFD363u));
            canvas.fill(body);
            canvas.save();
            canvas.clip(body);
            ui::setFill(canvas, 0x333333u);
            // The left edge of each band, ten wide.
            for (const float left : {10.0f, -10.0f, -30.0f})
            {
                canvas.fillRect(left, -25.0f, 10.0f, 50.0f);
            }
            canvas.restore();
            ui::setStroke(canvas, rimColor(attr, 0xCFAB50u));
            canvas.stroke(body);

            clubbedFeelers();
            canvas.restore();
            break;
        }

        case MobArt::Shell:
        {
            // Drawn for a radius of 30 and nudged 3 back along its axis: a hinge
            // tab behind, the fan of the shell over it -- a 144 degree arc of the
            // rim closed by three curves through the hinge -- and four ridges
            // fanning out from the hinge across it. One sand colour; everything
            // but the fan is its 0.9 shade. It holds still.
            const std::uint32_t base = bodyColor(attr, 0xFCDD86u);
            /// The fan's rim runs this far either side of the shell's axis.
            constexpr double kRimHalfAngle = 72.0 * kPi / 180.0;

            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            canvas.translate(-3.0f, 0.0f);
            roundStrokes(canvas, 5.0);

            const std::uint32_t outline = shadeOf(base, 0.9);

            // The hinge tab, filled and ringed in the outline shade.
            ui::setFill(canvas, outline);
            ui::setStroke(canvas, outline);
            canvas.beginPath();
            canvas.moveTo(-20.0f, -15.0f);
            canvas.quadraticCurveTo(-15.0f, 0.0f, -20.0f, 15.0f);
            canvas.lineTo(0.0f, 3.0f);
            canvas.lineTo(0.0f, -3.0f);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();

            // The fan: the rim from -72 to +72 degrees, then back through the
            // hinge. Its last curve ends where the rim began -- florr's own
            // constant for that point, (9.2705, -28.5317), is 30 at -72 degrees.
            ui::setFill(canvas, base);
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 30.0f, static_cast<float>(-kRimHalfAngle),
                       static_cast<float>(kRimHalfAngle));
            canvas.quadraticCurveTo(0.0f, 20.0f, -15.0f, 8.0f);
            canvas.quadraticCurveTo(-20.0f, 0.0f, -15.0f, -8.0f);
            canvas.quadraticCurveTo(0.0f, -20.0f, 9.270508766174316f, -28.531696319580078f);
            canvas.closePath();
            canvas.fill();
            canvas.stroke();

            // The ridges, each its own stroke, outermost first.
            canvas.setLineWidth(4.0f);
            const auto ridge = [&](float x0, float y0, float cy, float x1, float y1)
            {
                canvas.beginPath();
                canvas.moveTo(x0, y0);
                canvas.quadraticCurveTo(0.0f, cy, x1, y1);
                canvas.stroke();
            };
            ridge(12.0f, 15.0f, 8.0f, -8.0f, 5.0f);
            ridge(17.4f, 6.0f, 3.2f, -6.2f, 2.0f);
            ridge(17.4f, -6.0f, -3.2f, -6.2f, -2.0f);
            ridge(12.0f, -15.0f, -8.0f, -8.0f, -5.0f);

            canvas.restore();
            break;
        }

        case MobArt::Starfish:
        {
            // Drawn for a radius of 20: five arms whose tips sit 30 out, joined
            // by curves pulled almost to the centre, filled and ringed twice --
            // a 10-wide ring in the body's 0.9 shade, then a 5-wide one in the
            // body colour over it -- and a row of pale spots running out along
            // each arm.
            //
            // It wears its damage. Each arm is full length while the starfish's
            // health is above that arm's threshold and shrinks to half length
            // below it, taking its two outer spots with it: the arm at 288
            // degrees goes below 80% health, the one at 72 below 60%, the one at
            // 216 below 40%, the one at 144 below 20%. The arm along the facing
            // never goes. (florr eases each arm between its two lengths over a
            // few frames; here it snaps.)
            //
            // And it spins while it hunts: florr turns it at 5 rad/s times its
            // eased locked-on blend, accumulating the angle frame by frame --
            // which is 5 rad/s of `aggroMs`, so the turn picks up as it locks on
            // and stops where it is when it lets go. (florr also spins it back
            // at 2 rad/s on a second state flag the attributes do not carry;
            // that counter-turn is left out.)
            const std::uint32_t body = bodyColor(attr, 0xD14F4Du);
            constexpr int kArms = 5;
            /// The curves between two tips have their control point at this
            /// fraction of the sum of the tips -- almost at the centre, which is
            /// what makes the arms.
            constexpr double kWaist = 0.05;
            /// The health below which each arm, by its place round the body,
            /// is lost.
            constexpr double kArmLostBelow[kArms] = {0.0, 0.6, 0.2, 0.4, 0.8};
            /// The spots along an arm: how far out, how big, and how much of
            /// the arm must be left for it to show.
            struct Spot
            {
                double distance, radius, needs;
            };
            constexpr Spot kSpots[] = {{25.0, 2.0, 0.8}, {18.0, 3.0, 0.5}, {9.0, 4.0, 0.0}};

            canvas.save();
            const double s = attr.radius / 20.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // florr keeps the angle wrapped to a turn; so does this, for the float.
            canvas.rotate(static_cast<float>(std::fmod(attr.aggroMs * (5.0 / 1000.0), kTau)));

            // 1 for a whole arm, 0 for a lost one; a lost arm keeps half its
            // length.
            double arm[kArms];
            Vec2 tip[kArms];
            for (int i = 0; i < kArms; ++i)
            {
                arm[i] = attr.health >= kArmLostBelow[i] ? 1.0 : 0.0;
                const double reach = 30.0 * (0.5 + 0.5 * arm[i]);
                tip[i] = Vec2::fromAngle(kTau * i / kArms, reach);
            }

            Path2D shape;
            shape.moveTo(static_cast<float>(tip[0].x), static_cast<float>(tip[0].y));
            for (int i = 1; i <= kArms; ++i)
            {
                const Vec2 from = tip[i - 1];
                const Vec2 to = tip[i % kArms];
                shape.quadraticCurveTo(static_cast<float>((from.x + to.x) * kWaist),
                                       static_cast<float>((from.y + to.y) * kWaist),
                                       static_cast<float>(to.x), static_cast<float>(to.y));
            }
            shape.closePath();

            roundStrokes(canvas, 10.0);
            const std::uint32_t outline = shadeOf(body, 0.9);
            ui::setFill(canvas, outline);
            ui::setStroke(canvas, outline);
            canvas.fill(shape);
            canvas.stroke(shape);

            canvas.setLineWidth(5.0f);
            ui::setFill(canvas, body);
            ui::setStroke(canvas, body);
            canvas.fill(shape);
            canvas.stroke(shape);

            ui::setFill(canvas, 0xD4766Cu);
            for (int i = 0; i < kArms; ++i)
            {
                const double angle = kTau * i / kArms;
                for (const Spot &spot : kSpots)
                {
                    if (arm[i] < spot.needs)
                        continue;
                    const Vec2 at = Vec2::fromAngle(angle, spot.distance);
                    canvas.fillCircle(static_cast<float>(at.x), static_cast<float>(at.y),
                                      static_cast<float>(spot.radius));
                }
            }

            canvas.restore();
            break;
        }

        case MobArt::Jellyfish:
        {
            // Drawn for a radius of 50: eight tentacles trailing from just inside
            // the bell, then the bell over them -- an opaque white rim and a
            // half-clear white disc. florr drops the renderer's opacity to 0.7
            // for the tentacles only, so they read as ghostly beside the solid
            // rim.
            //
            // The tentacles sway on the mob's clock, each on its own phase: a
            // tentacle leaves the bell along its spoke and bends
            // 0.5 sin(0.003 t + 37 i) off it. (florr runs that clock six times as
            // fast while a second state flag is up, one the attributes do not
            // carry; here it always runs at the resting rate.)
            canvas.save();
            const double s = attr.radius / 50.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // Each tentacle is its own stroke, as florr draws them, so where two
            // translucent ones cross they do not merge into one.
            roundStrokes(canvas, 7.0);
            ui::setStroke(canvas, 0xFFFFFFu, 178.0 / 255.0);
            for (int i = 0; i < 8; ++i)
            {
                const double spoke = kTau * i / 8;
                const double phase = attr.clockMs * 0.003 + 37.0 * i;
                const double sway = 0.5 * std::sin(std::fmod(phase, kTau));
                const Vec2 root = Vec2::fromAngle(spoke, 45.0);
                const Vec2 bend = Vec2::fromAngle(spoke, 50.0);
                const Vec2 tip = root + Vec2::fromAngle(spoke + sway, 40.0);
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(root.x), static_cast<float>(root.y));
                canvas.quadraticCurveTo(static_cast<float>(bend.x), static_cast<float>(bend.y),
                                        static_cast<float>(tip.x), static_cast<float>(tip.y));
                canvas.stroke();
            }

            ui::setStroke(canvas, 0xFFFFFFu);
            canvas.setLineWidth(4.0f);
            canvas.strokeCircle(0.0f, 0.0f, 50.0f);
            ui::setFill(canvas, 0xFFFFFFu, 127.0 / 255.0);
            canvas.fillCircle(0.0f, 0.0f, 48.0f);

            canvas.restore();
            break;
        }

        case MobArt::Dandelion:
        {
            // Drawn for a radius of 25: a white head ringed in its 0.9 shade
            // over the roots of ten dark stems.
            //
            // florr draws a dandelion two ways. Standing in the world, it paints
            // only the head and ten dark stems from 25 out to 25 + 6u -- u a
            // uniform draw per stem from a minstd_rand0 seeded with the mob's id
            // (its low 15 bits, 0 read as 1), so each dandelion has its own
            // ragged fringe and keeps it. The seeds are not the head's to draw
            // there: they are separate petals, each carrying its own 16-long
            // stem, and in this game real entities that draw themselves. With no
            // mob behind it -- a picture -- the render fills them in itself: all
            // ten stems run out to 45 and each is capped with a seed, a white
            // disc ringed in the same 0.9 shade as the head, laid over
            // everything.
            const std::uint32_t head = bodyColor(attr, 0xFFFFFFu);
            constexpr int kStems = 10;
            constexpr float kStemRoot = 25.0f;
            /// Where every stem ends, and its seed sits, in a picture.
            constexpr float kSeedDistance = 45.0f;

            canvas.save();
            const double s = attr.radius / 25.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            roundStrokes(canvas, 7.0);
            ui::setStroke(canvas, 0x333333u);
            std::uint32_t draw = attr.seed & 0x7FFFu;
            if (draw == 0)
                draw = 1;
            canvas.beginPath();
            for (int i = 0; i < kStems; ++i)
            {
                float reach = kSeedDistance;
                if (attr.inWorld)
                {
                    draw = minstdStep(draw, 16807u);
                    reach = kStemRoot + minstdUnit(draw) * 6.0f;
                }
                const float angle = static_cast<float>(kTau * i / kStems);
                const float c = std::cos(angle);
                const float sn = std::sin(angle);
                canvas.moveTo(c * kStemRoot, sn * kStemRoot);
                canvas.lineTo(c * reach, sn * reach);
            }
            canvas.stroke();

            const std::uint32_t ring = shadeOf(head, 0.9);
            ui::setFill(canvas, ring);
            canvas.fillCircle(0.0f, 0.0f, 26.5f);
            ui::setFill(canvas, head);
            canvas.fillCircle(0.0f, 0.0f, 23.5f);

            if (!attr.inWorld)
            {
                for (int i = 0; i < kStems; ++i)
                {
                    const float angle = static_cast<float>(kTau * i / kStems);
                    const float x = std::cos(angle) * kSeedDistance;
                    const float y = std::sin(angle) * kSeedDistance;
                    ui::setFill(canvas, ring);
                    canvas.fillCircle(x, y, 10.5f);
                    ui::setFill(canvas, head);
                    canvas.fillCircle(x, y, 7.5f);
                }
            }

            canvas.restore();
            break;
        }

        case MobArt::Fly:
        {
            // A grey disc of radius 14 with a pair of pale wings over its back.
            // florr sizes the fly from its rarity alone rather than the entity's
            // radius, at 1x for a common one, so the disc IS the design radius.
            const std::uint32_t body = bodyColor(attr, 0x555555u);
            canvas.save();
            const double s = attr.radius / 14.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);

            ui::setFill(canvas, body);
            ui::setStroke(canvas, shadeOf(body, 0.9));
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 14.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.stroke();

            beatingWings(0xEEEEEEu);
            canvas.restore();
            break;
        }

        case MobArt::Leafbug:
        case MobArt::LeafbugShiny:
        {
            // Drawn for a radius of 20. A leaf for a body -- an outline, a fill
            // and five veins, all SVG paths florr ships -- on eight dark legs,
            // with two curled antennae at its tip.
            //
            // The legs step on the ground it covers, exactly as the scorpion's
            // do: four a side, each swinging 0.2 rad about its rest angle a
            // quarter turn behind the one before. The antennae sway on the claw
            // beat, each turning about its own root, opposite ways, closing
            // toward each other and opening again.
            //
            // The golden leafbug is the same mob in gold: florr swaps every
            // colour but the legs' for its own literal set.
            const bool gold = art == MobArt::LeafbugShiny;
            const std::uint32_t antennaColor = gold ? 0x403F30u : 0x3C4030u;
            const std::uint32_t rim = rimColor(attr, gold ? 0xBEBE2Au : 0x21853Cu);
            const std::uint32_t leaf = bodyColor(attr, gold ? 0xEBEB34u : 0x32A852u);
            constexpr double kLegRest[4] = {-0.7, -0.23333333333333334, 0.23333333333333325, 0.7};
            /// Each antenna turns about its root, in asset space.
            constexpr float kAntennaRootX = 145.46400451660156f;
            constexpr float kAntennaRootY[2] = {117.27400207519531f, 132.82800292968750f};
            static const Path2D antennae[2] = {
                svgPathData("M146.353 115.34c-1.239-.257-2.656.415-2.916 1.551-.26 1.137.736 "
                            "2.307 1.974 2.565 2.17.452 4.538 1.007 6.012 1.523 1.474.516 3.61 "
                            "1.529 4.555 2.176.575.394 1.37.332 1.809-.178.438-.51.267-1.187"
                            "-.223-1.67-1.071-1.053-3.074-2.497-4.797-3.456-1.722-.958-3.835"
                            "-1.974-6.414-2.51z"),
                svgPathData("M146.353 134.76c-1.239.258-2.656-.414-2.916-1.551-.26-1.137.736"
                            "-2.307 1.974-2.565 2.17-.451 4.538-1.007 6.012-1.523 1.474-.516 "
                            "3.61-1.529 4.555-2.176.575-.394 1.37-.332 1.809.178.438.51.267 "
                            "1.187-.223 1.67-1.071 1.053-3.074 2.498-4.797 3.456-1.722.959-3.835 "
                            "1.974-6.414 2.511z"),
            };
            static const Path2D body = svgPathData(
                "M114.045 134.44c7.33 3.79 16.537 3.893 21.935 2.174 5.398-1.719 11.031-6.262 "
                "11.031-11.564 0-5.301-5.633-9.845-11.03-11.564-5.399-1.719-14.607-1.615-21.936 "
                "2.175-7.329 3.79-10.128 7.171-10.128 9.39 0 2.217 2.8 5.598 10.128 9.388z");
            /// The midrib, then two pairs of side veins.
            static const Path2D veins[5] = {
                svgPathData("M112.03 123.771c-.708.022-1.28.573-1.28 1.28 0 .706.573 1.257 1.28 "
                            "1.278l27.493.845c1.172.036 2.123-.95 2.123-2.124 0-1.173-.951-2.16"
                            "-2.123-2.124z"),
                svgPathData("M129.271 116.45c-.54-.458-1.31-.499-1.809 0-.5.5-.457 1.27 0 "
                            "1.81l6.741 7.935c.76.894 2.174.83 3.004 0 .83-.83.894-2.244 0-3.004z"),
                svgPathData("M129.271 133.65c-.54.458-1.31.5-1.809 0-.5-.5-.457-1.27 0-1.809"
                            "l6.741-7.936c.76-.893 2.174-.829 3.004 0 .83.83.894 2.245 0 3.004z"),
                svgPathData("M118.95 118.309c-.407-.346-.988-.377-1.365 0s-.346.958 0 1.365"
                            "l5.088 5.99c.573.675 1.64.626 2.267 0 .626-.626.675-1.694 0-2.267z"),
                svgPathData("M118.95 131.792c-.407.345-.988.377-1.365 0-.377-.378-.346-.959 0"
                            "-1.366l5.088-5.99c.573-.674 1.64-.626 2.267 0 .626.626.675 1.694 0 "
                            "2.267z"),
            };

            canvas.save();
            const double s = attr.radius / 20.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // --- legs ------------------------------------------------------
            // Drawn at half the body's scale, from the origin; the -y flank is
            // the +y one mirrored through the body's axis.
            canvas.save();
            canvas.scale(0.5f, 0.5f);
            roundStrokes(canvas, 7.0);
            ui::setStroke(canvas, 0x333333u);
            const double stride = attr.distance * kGaitRadiansPerUnitWalked;
            canvas.beginPath();
            for (const double side : {-1.0, 1.0})
            {
                for (int k = 0; k < 4; ++k)
                {
                    double angle = kLegRest[k] -
                                   0.2 * std::cos(side * kPi * 0.5 + k * kPi * 0.5 + stride);
                    if (side < 0)
                        angle = -kPi - angle;
                    const double x = std::sin(angle) * 37.0;
                    const double y = std::cos(angle) * 37.0;
                    canvas.moveTo(0.0f, 0.0f);
                    canvas.quadraticCurveTo(static_cast<float>(x * 0.8),
                                            static_cast<float>(y * 0.5), static_cast<float>(x),
                                            static_cast<float>(y));
                }
            }
            canvas.stroke();
            canvas.restore();

            // The body art sits about (123, 125.051) in its own asset space.
            canvas.translate(-123.0f, -125.0510025024414f);

            // --- antennae --------------------------------------------------
            // The one rooted on -y turns toward +y and its twin the other way.
            const double sway = clawBeat(attr);
            ui::setFill(canvas, antennaColor);
            for (int i = 0; i < 2; ++i)
            {
                const double side = i == 0 ? 1.0 : -1.0;
                canvas.save();
                canvas.translate(kAntennaRootX, kAntennaRootY[i]);
                canvas.rotate(static_cast<float>(side * 0.1 * sway));
                canvas.translate(-kAntennaRootX, -kAntennaRootY[i]);
                canvas.fill(antennae[i]);
                canvas.restore();
            }

            // --- body ------------------------------------------------------
            // The rim goes down first and the leaf over it, so only its outer
            // half shows.
            roundStrokes(canvas, 6.370999813079834);
            ui::setStroke(canvas, rim);
            canvas.stroke(body);
            ui::setFill(canvas, leaf);
            canvas.fill(body);
            ui::setFill(canvas, rim);
            for (const Path2D &vein : veins)
                canvas.fill(vein);

            canvas.restore();
            break;
        }

        case MobArt::Mantis:
        {
            // Drawn for a radius of 20. Six legs drawn in code under the body,
            // and the body itself from an illustration in its own coordinates,
            // which florr centres by translating (-130, -121.653): a long oval
            // with its rim laid down first so the fill covers its inner half,
            // three creases and a sliver down the back in the rim's colour, and
            // two feelers.
            //
            // The legs are the scorpion's, three a side instead of four (it
            // skips the scorpion's third rest angle), at 0.6 scale, stepping on
            // the ground it covers. florr starts that gait two radians in.
            const std::uint32_t rim = rimColor(attr, 0x78A62Eu);
            constexpr double kLegRest[3] = {-0.7, -0.23333333333333334, 0.7};
            constexpr double kLegPhase[3] = {0.0, kPi * 0.5, kPi * 1.5};
            static const Path2D body = svgPathData(
                "M141.242 133.208c-5.478 1.997-14.725 3.67-23.407.443-8.682-3.225-11.779-8.116"
                "-11.779-11.856 0-3.739 3.097-8.63 11.78-11.855 8.681-3.226 17.928-1.554 23.406"
                ".443 5.479 1.996 10.32 5.915 10.32 11.412 0 5.498-4.841 9.417-10.32 11.413z");
            static const Path2D creases[3] = {
                svgPathData("M126.06 112.534c-1.89.068-4.22.31-6.068.712-1.847.402-4.04 1.143"
                            "-5.75 1.859"),
                svgPathData("M126.06 131.056c-1.89-.067-4.22-.31-6.068-.711-1.847-.402-4.04"
                            "-1.143-5.75-1.86"),
                svgPathData("M136.928 114.461c-1.67 3.68-2.148 5.614-2.148 7.334 0 1.72.478 "
                            "3.654 2.148 7.335"),
            };
            static const Path2D spine = svgPathData("m111.679 121.653 22.936-.699v1.399z");
            static const Path2D feelers[2] = {
                svgPathData("M147.841 117.235s7.324-.831 12.345-3.77c5.022-2.94 9.613-9.081 "
                            "9.613-9.081s-7.627 5.574-10.54 7.279c-2.912 1.704-11.418 5.572"
                            "-11.418 5.572z"),
                svgPathData("M147.841 126.356s7.324.831 12.345 3.77c5.022 2.94 9.613 9.081 "
                            "9.613 9.081s-7.627-5.574-10.54-7.279c-2.912-1.705-11.418-5.572"
                            "-11.418-5.572z"),
            };

            canvas.save();
            const double s = attr.radius / 20.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // --- legs ------------------------------------------------------
            // One stroke each, the +y flank's mirrored through the body's axis.
            canvas.save();
            canvas.scale(0.6f, 0.6f);
            ui::setStroke(canvas, 0x333333u);
            roundStrokes(canvas, 5.0);
            const double stride = attr.distance * kGaitRadiansPerUnitWalked + 2.0;
            for (const double side : {-1.0, 1.0})
            {
                for (int k = 0; k < 3; ++k)
                {
                    double angle =
                        kLegRest[k] - 0.2 * std::cos(side * kPi * 0.5 + kLegPhase[k] + stride);
                    if (side < 0)
                        angle = -kPi - angle;
                    const double x = std::sin(angle) * 37.0;
                    const double y = std::cos(angle) * 37.0;
                    canvas.beginPath();
                    canvas.moveTo(0.0f, 0.0f);
                    canvas.quadraticCurveTo(static_cast<float>(x * 0.8),
                                            static_cast<float>(y * 0.5), static_cast<float>(x),
                                            static_cast<float>(y));
                    canvas.stroke();
                }
            }
            canvas.restore();

            // --- body ------------------------------------------------------
            canvas.translate(-130.0f, -121.65299987792969f);
            ui::setStroke(canvas, rim);
            roundStrokes(canvas, 6.400000095367432);
            canvas.stroke(body);
            ui::setFill(canvas, bodyColor(attr, 0x9ACC46u));
            canvas.fill(body);

            roundStrokes(canvas, 3.2);
            for (const Path2D &crease : creases)
                canvas.stroke(crease);
            canvas.stroke(spine);

            // The feelers are slivers florr only ever outlines.
            ui::setStroke(canvas, 0x353535u);
            roundStrokes(canvas, 2.677);
            for (const Path2D &feeler : feelers)
                canvas.stroke(feeler);

            canvas.restore();
            break;
        }

        case MobArt::Bush:
        {
            // Drawn for a radius of 30: a five-lobed leaf rosette -- florr's SVG
            // asset, ringed in the leaf's rim colour -- with a vein down each
            // lobe and a spray of small veins either side of it. The leafbug's
            // own two greens. It does not move.
            static const Path2D body = svgPathData(
                "M156.887 126.067c.607-1.867-.825-5.478-5.957-10.673-2.41-2.44-5.391-4.3-8.395"
                "-5.599 1.667-2.816 2.985-6.073 3.5-9.463 1.1-7.22.135-10.983-1.453-12.137-1.589"
                "-1.154-5.465-.908-11.991 2.368-3.065 1.538-5.756 3.798-7.92 6.253-2.163-2.455"
                "-4.854-4.715-7.918-6.253-6.527-3.276-10.403-3.521-11.991-2.367-1.589 1.153-2.553"
                " 4.916-1.454 12.136.516 3.39 1.833 6.647 3.5 9.463-3.004 1.3-5.984 3.16-8.394 "
                "5.599-5.132 5.195-6.564 8.806-5.958 10.673.607 1.867 3.888 3.947 11.093 5.133 "
                "3.383.557 6.889.31 10.081-.404.308 3.257 1.157 6.668 2.732 9.713 3.355 6.487 "
                "6.347 8.963 8.31 8.963s4.955-2.477 8.31-8.963c1.575-3.046 2.423-6.456 2.73-9.713 "
                "3.193.714 6.698.961 10.082.404 7.206-1.186 10.487-3.266 11.093-5.133z");
            // Filled one at a time, as florr does, so two veins that cross can
            // never cancel each other's winding.
            static constexpr const char *kVeins[25] = {
                "M139.185 112.312c.58-.238 1.238-.062 1.522.495.284.557.038 1.194-.495 1.522"
                "l-7.844 4.836c-.884.545-2.057.104-2.528-.821-.471-.925-.139-2.134.821-2.528z",
                "M134.48 126.79c.33.533.966.778 1.523.494.557-.284.733-.944.495-1.523l-3.504"
                "-8.523c-.395-.96-1.603-1.293-2.528-.821-.925.471-1.366 1.644-.821 2.528z",
                "M145.94 116.236c.437-.18.934-.047 1.149.373.214.42.028.902-.374 1.15l-5.92 3.65"
                "c-.668.411-1.553.078-1.91-.62-.355-.698-.104-1.61.621-1.908z",
                "M142.252 127.585c.248.403.729.588 1.15.373.42-.214.552-.712.373-1.149l-2.645"
                "-6.433c-.298-.725-1.21-.976-1.908-.62-.699.355-1.032 1.24-.62 1.908z",
                "M147.19 121.725c.589.214.92.832.726 1.427-.193.595-.825.9-1.426.727l-21.636"
                "-6.244c-.997-.288-1.527-1.381-1.206-2.369.32-.987 1.392-1.56 2.368-1.206z",
                "M125.788 138.47c-.02.627-.507 1.133-1.132 1.133-.625 0-1.111-.507-1.132-1.132"
                "l-.748-22.506c-.034-1.038.842-1.88 1.88-1.88 1.038 0 1.914.842 1.88 1.88z",
                "M132.293 128.199c.406.477.442 1.158 0 1.6-.442.443-1.124.406-1.601 0l-7.024"
                "-5.966c-.79-.672-.734-1.924 0-2.658.735-.734 1.987-.791 2.659 0z",
                "M117.07 128.199c-.405.477-.442 1.158 0 1.6.442.443 1.124.406 1.601 0l7.024"
                "-5.966c.79-.672.734-1.924 0-2.658s-1.986-.791-2.659 0z",
                "M130.648 135.835c.306.36.334.875 0 1.209-.334.334-.848.306-1.208 0l-5.302"
                "-4.503c-.597-.508-.554-1.453 0-2.007s1.5-.597 2.007 0z",
                "M118.715 135.835c-.306.36-.334.875 0 1.209.334.334.848.306 1.209 0l5.3-4.503"
                "c.598-.508.555-1.453 0-2.007-.553-.554-1.498-.597-2.006 0z",
                "M138.916 98.067c.351-.52.255-1.214-.25-1.582-.506-.367-1.197-.243-1.582.25"
                "l-13.833 17.77c-.638.818-.424 2.015.416 2.625.84.61 2.043.444 2.625-.416z",
                "M138.14 110.2c.61-.147 1.04-.677.942-1.295-.098-.617-.671-.988-1.295-.94l-9.19"
                ".698c-1.034.078-1.724 1.125-1.562 2.15.163 1.026 1.142 1.808 2.15 1.563z",
                "M125.826 101.253c-.048-.625.323-1.197.94-1.295.618-.098 1.148.333 1.296.94"
                "l2.175 8.956c.245 1.009-.537 1.988-1.562 2.15-1.026.163-2.072-.527-2.151-1.562z",
                "M141.299 103.055c.46-.111.784-.511.71-.977-.074-.466-.506-.746-.977-.71l-6.936"
                ".527c-.781.06-1.302.85-1.18 1.623.123.774.862 1.364 1.624 1.18z",
                "M131.645 96.041c-.036-.471.244-.903.71-.977.466-.074.866.251.978.71l1.642 6.76"
                "c.185.76-.406 1.5-1.18 1.623-.774.122-1.564-.398-1.623-1.18z",
                "M103.372 123.707c-.602.174-1.233-.132-1.427-.727-.193-.594.139-1.213.727-1.426"
                "l21.174-7.666c.976-.353 2.048.22 2.368 1.207.321.987-.21 2.08-1.207 2.368z",
                "M115.151 126.72c-.328.533-.965.778-1.522.494-.557-.284-.733-.944-.495-1.523"
                "l3.504-8.523c.395-.96 1.603-1.293 2.528-.821.925.471 1.366 1.644.821 2.528z",
                "M110.447 112.242c-.58-.238-1.238-.062-1.522.495-.284.557-.038 1.194.495 1.522"
                "l7.844 4.836c.884.545 2.057.104 2.528-.821.471-.925.139-2.134-.821-2.528z",
                "M107.38 127.515c-.248.403-.729.588-1.15.373-.42-.214-.552-.712-.373-1.149l2.645"
                "-6.433c.298-.725 1.21-.976 1.908-.62.699.355 1.032 1.241.62 1.908z",
                "M103.693 116.166c-.438-.18-.935-.047-1.15.373-.214.421-.028.902.374 1.15l5.92 "
                "3.65c.668.411 1.553.078 1.909-.62.356-.698.105-1.61-.62-1.908z",
                "M112.27 96.324c-.386-.495-1.076-.618-1.582-.25-.506.367-.601 1.062-.25 1.58"
                "l12.624 18.648c.581.86 1.785 1.026 2.625.416.84-.61 1.054-1.807.416-2.626z",
                "M123.57 100.81c.047-.624-.324-1.197-.941-1.295-.618-.097-1.148.333-1.296.941"
                "l-2.175 8.955c-.245 1.01.537 1.989 1.563 2.15 1.025.163 2.072-.526 2.15-1.562z",
                "M111.254 109.758c-.608-.148-1.038-.678-.94-1.295.097-.618.67-.989 1.295-.941"
                "l9.188.698c1.036.079 1.725 1.126 1.563 2.15-.162 1.026-1.142 1.808-2.15 1.563z",
                "M117.75 95.599c.036-.472-.244-.904-.71-.978-.466-.073-.866.252-.978.71l-1.642 "
                "6.76c-.185.761.406 1.5 1.18 1.623.774.123 1.564-.398 1.623-1.18z",
                "M108.096 102.613c-.46-.112-.784-.511-.71-.978.074-.466.506-.746.978-.71l6.935"
                ".527c.782.06 1.302.85 1.18 1.624-.123.774-.862 1.364-1.624 1.179z",
            };
            static const std::vector<Path2D> veins = []
            {
                std::vector<Path2D> out;
                for (const char *d : kVeins)
                    out.push_back(svgPathData(d));
                return out;
            }();
            const std::uint32_t rim = rimColor(attr, 0x21853Cu);

            canvas.save();
            const double s = attr.radius / 30.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            // The rosette sits about (124.671, 115.5) in its own asset space.
            canvas.translate(-124.6709976196289f, -115.5f);

            roundStrokes(canvas, 7.048999786376953);
            ui::setStroke(canvas, rim);
            canvas.stroke(body);
            ui::setFill(canvas, bodyColor(attr, 0x32A852u));
            canvas.fill(body);
            ui::setFill(canvas, rim);
            for (const Path2D &vein : veins)
                canvas.fill(vein);

            canvas.restore();
            break;
        }

        case MobArt::Roach:
        {
            // Drawn for a radius of 20, and drawn from an illustration rather
            // than in code: every part is a path in the artwork's own
            // coordinates, which florr centres by translating (-128, -138.5). A
            // round head, a body with a scoop in its nose for the head, two
            // feelers, two oval marks on the back and two arcs across the rear.
            // Its colours are the artwork's own, not shades of one base.
            // Nothing moves: florr's roach has no legs and keeps no clock.
            const std::uint32_t bodyRim = rimColor(attr, 0x843E16u);
            static const Path2D body = svgPathData(
                "M129.955 123.095c-12.79 0-23.159 6.897-23.16 15.405.001 8.508 10.37 15.404 "
                "23.16 15.405 6.994-.007 13.61-2.118 17.998-5.74-3.978-1.303-6.893-5.159-6.893"
                "-9.665 0-4.516 2.927-8.38 6.918-9.674-4.397-3.624-11.022-5.73-18.023-5.73z");
            static const Path2D feelerLeft = svgPathData(
                "M149.734 135.404s5.738-.815 9.619-3.2c3.88-2.384 7.348-7.226 7.348-7.226s-5.868 "
                "4.477-8.119 5.86c-2.25 1.383-8.848 4.566-8.848 4.566z");
            static const Path2D feelerRight = svgPathData(
                "M149.734 141.596s5.738.815 9.619 3.2c3.88 2.383 7.348 7.226 7.348 7.226s-5.868"
                "-4.477-8.119-5.86c-2.25-1.384-8.848-4.566-8.848-4.566z");
            static const Path2D arcLeft =
                svgPathData("M125.327 131.326a26.767 26.767 0 0 0-10.796 3.153");
            static const Path2D arcRight =
                svgPathData("M125.327 145.674a26.767 26.767 0 0 1-10.796-3.153");

            canvas.save();
            const double s = attr.radius / 20.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            canvas.translate(-128.0f, -138.5f);

            // The head sits in the body's scoop, a hair taller than it is long.
            ui::setFill(canvas, 0x6C3619u);
            canvas.beginPath();
            canvas.ellipse(144.94500732421875f, 138.5f, 7.960999965667725f, 8.006f, 0.0f, 0.0f,
                           static_cast<float>(kTau));
            canvas.fill();
            ui::setStroke(canvas, 0x522812u);
            roundStrokes(canvas, 3.444999933242798);
            canvas.stroke();

            ui::setFill(canvas, bodyColor(attr, 0x9B4E23u));
            canvas.fill(body);
            ui::setStroke(canvas, bodyRim);
            canvas.stroke(body);

            // The feelers are slivers florr only ever outlines: their 2.46-wide
            // rim is the whole of them.
            ui::setStroke(canvas, 0x353535u);
            roundStrokes(canvas, 2.46);
            canvas.stroke(feelerLeft);
            canvas.stroke(feelerRight);

            // The two oval marks on the back, each tilted 0.44 rad away from
            // the body's axis.
            ui::setFill(canvas, bodyRim);
            for (int i = 0; i < 2; ++i)
            {
                const float tilt = i == 0 ? 0.4399999976158142f : -0.4399999976158142f;
                canvas.beginPath();
                canvas.ellipse(134.78f, i == 0 ? 132.246f : 144.752f, 3.139f, 4.627f, tilt, 0.0f,
                               static_cast<float>(kTau));
                canvas.fill();
            }

            ui::setStroke(canvas, bodyRim);
            roundStrokes(canvas, 3.937000036239624);
            canvas.stroke(arcLeft);
            canvas.stroke(arcRight);

            canvas.restore();
            break;
        }

        case MobArt::Moth:
        {
            // Drawn for a radius of 25: a dark disc with a lighter one inside
            // it, no outline, the bee's feelers set back by 8, and the fly's
            // wings in white, half again as large and nudged forward.
            canvas.save();
            const double s = attr.radius / 25.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 5.0);

            ui::setFill(canvas, rimColor(attr, 0x4B4135u));
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 25.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            ui::setFill(canvas, bodyColor(attr, 0x6A5C4Cu));
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 20.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();

            canvas.save();
            canvas.translate(-8.0f, 0.0f);
            clubbedFeelers();
            canvas.restore();

            canvas.save();
            canvas.scale(1.5f, 1.5f);
            canvas.translate(3.0f, 0.0f);
            beatingWings(0xFFFFFFu);
            canvas.restore();

            canvas.restore();
            break;
        }

        case MobArt::Firefly:
        case MobArt::FireflyMagic:
        {
            // Drawn for a radius of 25, everything 4 units forward of the mob's
            // centre. A lantern of an abdomen with one dark band across it, two
            // translucent wings, a round head, and over all of it a soft disc of
            // the lantern's own light.
            //
            // The wings beat on the claw beat, each swinging up to 0.1 pi toward
            // the body's axis. The light breathes on the clock, its radius
            // swelling between 20 and 50 once every 2 pi / 0.005 ms, about
            // 1.26 s, whatever the firefly is doing -- and only in the world:
            // florr does not light a firefly's picture on a bestiary card.
            //
            // The magic firefly is the same insect in cyan, head included, its
            // light a touch greener than its body. A summon's lantern is the
            // yellow; its light is light, not body, and keeps its own colour.
            const bool magic = art == MobArt::FireflyMagic;
            const std::uint32_t abdomen = bodyColor(attr, magic ? 0x77EAF9u : 0xF9EC77u);
            const std::uint32_t headColor = magic ? abdomen : 0x555555u;
            const std::uint32_t light = magic ? 0x77F7F9u : 0xF9EC77u;

            canvas.save();
            const double s = attr.radius / 25.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);
            canvas.translate(4.0f, 0.0f);

            // --- abdomen ---------------------------------------------------
            const std::uint32_t abdomenRim = shadeOf(abdomen, 0.9);
            canvas.beginPath();
            canvas.ellipse(-12.0f, 0.0f, 18.0f, 14.0f, 0.0f, 0.0f, static_cast<float>(kTau));
            ui::setFill(canvas, abdomen);
            canvas.fill();
            ui::setStroke(canvas, abdomenRim);
            canvas.stroke();
            // The band, 6 wide across the abdomen's middle.
            ui::setFill(canvas, abdomenRim);
            canvas.fillRect(-21.0f, -10.0f, 6.0f, 20.0f);

            // --- wings -----------------------------------------------------
            // Drawn 1.3 times the body's scale, each an ellipse splayed 0.1 pi
            // off the axis, laid down on its own so where the two overlap the
            // white doubles. florr halves the renderer's opacity for them.
            const double beat = clawBeat(attr);
            canvas.save();
            canvas.scale(1.2999999523162842f, 1.2999999523162842f);
            ui::setFill(canvas, 0xEEEEEEu, 127.0 / 255.0);
            for (const double side : {-1.0, 1.0})
            {
                canvas.save();
                canvas.rotate(static_cast<float>(side * 0.3141592653589793 * beat));
                canvas.beginPath();
                canvas.ellipse(-7.0f, static_cast<float>(side * 8.0), 12.0f, 9.0f,
                               static_cast<float>(-side * 0.3141592741012573), 0.0f,
                               static_cast<float>(kTau));
                canvas.fill();
                canvas.restore();
            }
            canvas.restore();

            // --- head ------------------------------------------------------
            canvas.beginPath();
            canvas.arc(8.0f, 0.0f, 14.0f, 0.0f, static_cast<float>(kTau));
            ui::setFill(canvas, headColor);
            canvas.fill();
            ui::setStroke(canvas, shadeOf(headColor, 0.9));
            canvas.stroke();

            // --- light -----------------------------------------------------
            // About the abdomen, at a third of the renderer's opacity.
            if (attr.inWorld)
            {
                const double reach = 35.0 + 15.0 * std::sin(std::fmod(attr.clockMs * 0.005, kTau));
                canvas.beginPath();
                canvas.arc(-12.0f, 0.0f, static_cast<float>(reach), 0.0f,
                           static_cast<float>(kTau));
                ui::setFill(canvas, light, 76.0 / 255.0);
                canvas.fill();
            }

            canvas.restore();
            break;
        }

        case MobArt::Dummy:
        {
            // florr draws its dummy with the code it draws a player's flower
            // with, set to a grey face that never changes its expression: a grey
            // disc ringed in its 0.9 shade, two black button eyes, each a tall
            // oval with a square glint in the middle that never looks anywhere,
            // and a mouth held dead straight. When its health runs out the eyes
            // become crosses, as a flower's do. (The flower code also washes the
            // face in a status colour -- a poisoned dummy goes purple -- but that
            // is an effect laid over the picture, like a hit flash.)
            const std::uint32_t body = bodyColor(attr, 0x999999u);
            constexpr std::uint32_t kInk = 0x111111u;
            /// An eye is a circle of this radius stretched twice as tall.
            constexpr double kEyeRadius = 3.0;
            constexpr double kEyeStretch = 2.0;

            canvas.save();
            const double s = attr.radius / 25.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            ui::setFill(canvas, shadeOf(body, 0.9));
            canvas.fillCircle(0.0f, 0.0f, 26.5f);
            ui::setFill(canvas, body);
            canvas.fillCircle(0.0f, 0.0f, 23.5f);

            const bool dead = attr.health <= 0.0;
            for (const double side : {-1.0, 1.0})
            {
                canvas.save();
                canvas.translate(static_cast<float>(side * 7.0), -5.0f);
                if (dead)
                {
                    // A dead eye's cross: two strokes 4 out along each diagonal.
                    constexpr float r = 4.0f;
                    roundStrokes(canvas, 3.0);
                    ui::setStroke(canvas, kInk);
                    canvas.beginPath();
                    canvas.moveTo(-r, -r);
                    canvas.lineTo(r, r);
                    canvas.stroke();
                    canvas.beginPath();
                    canvas.moveTo(r, -r);
                    canvas.lineTo(-r, r);
                    canvas.stroke();
                }
                else
                {
                    canvas.scale(1.0f, static_cast<float>(kEyeStretch));
                    ui::setFill(canvas, kInk);
                    canvas.fillCircle(0.0f, 0.0f, static_cast<float>(kEyeRadius));
                    // The glint is square in the face's own units, not stretched.
                    canvas.save();
                    canvas.scale(1.0f, static_cast<float>(1.0 / kEyeStretch));
                    ui::setFill(canvas, 0xEEEEEEu);
                    canvas.fillRect(-1.5f, -1.5f, 3.0f, 3.0f);
                    canvas.restore();
                    // A hairline round the oval, in the stretched frame like the
                    // oval.
                    ui::setStroke(canvas, kInk);
                    canvas.setLineWidth(0.5f);
                    canvas.strokeCircle(0.0f, 0.0f, static_cast<float>(kEyeRadius));
                }
                canvas.restore();
            }

            roundStrokes(canvas, 1.5);
            ui::setStroke(canvas, kInk);
            canvas.beginPath();
            canvas.moveTo(-6.0f, 10.0f);
            canvas.quadraticCurveTo(0.0f, 10.0f, 6.0f, 10.0f);
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::TermiteBaby:
        case MobArt::TermiteWorker:
        case MobArt::TermiteSoldier:
        {
            // florr's ants in termite gold, drawn for a radius of 17.5 (the
            // baby) or 20: a head with two mandibles, a worker adds an
            // abdomen behind it, a soldier wings over that. Every part is a
            // disc filled and then ringed 7 wide. Unlike an ant's, a termite's
            // mandibles are bent rather than curved -- two straight pieces --
            // and they twitch on the claw beat, the tips a unit inward at the
            // end of each squeeze. The soldier's wings beat on that same
            // value, each turning a tenth of a turn about the body's centre at
            // the end of a squeeze.
            const std::uint32_t rim = rimColor(attr, 0xA1822Du);
            const std::uint32_t fill = bodyColor(attr, 0xC7A138u);
            const bool baby = art == MobArt::TermiteBaby;
            const auto segment = [&canvas, rim, fill](float x, float r)
            {
                ui::setFill(canvas, fill);
                ui::setStroke(canvas, rim);
                canvas.beginPath();
                canvas.arc(x, 0.0f, r, 0.0f, static_cast<float>(kTau));
                canvas.fill();
                canvas.stroke();
            };

            canvas.save();
            const double s = attr.radius / (baby ? 17.5 : 20.0);
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 7.0);

            const float pinch = static_cast<float>(clawBeat(attr));
            if (!baby)
                segment(-8.0f, 10.0f);
            if (art == MobArt::TermiteSoldier)
            {
                ui::setFill(canvas, 0xEEEEEEu, 127.0 / 255.0);
                for (const double side : {-1.0, 1.0})
                {
                    canvas.save();
                    canvas.rotate(static_cast<float>(side * kPi / 10.0 * pinch));
                    canvas.beginPath();
                    canvas.ellipse(-7.0f, static_cast<float>(8.0 * side), 15.0f, 7.0f,
                                   static_cast<float>(-side * kPi / 10.0), 0.0f,
                                   static_cast<float>(kTau));
                    canvas.fill();
                    canvas.restore();
                }
            }

            const float head = baby ? 0.0f : 8.0f;
            ui::setStroke(canvas, 0x292929u);
            canvas.beginPath();
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.moveTo(head, 7.0f * side);
                canvas.lineTo(head + 15.0f, (10.0f - pinch) * side);
                canvas.lineTo(head + 22.0f, (5.0f - pinch) * side);
            }
            canvas.stroke();

            segment(head, 14.0f);

            canvas.restore();
            break;
        }

        case MobArt::TermiteOvermind:
        {
            // Drawn for a radius of 14: one round head ringed 3 wide, and two
            // small curved mandibles under it, set 4 forward, twitching half
            // a unit on the claw beat.
            const float pinch = static_cast<float>(clawBeat(attr)) * 0.5f;
            canvas.save();
            const double s = attr.radius / 14.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            roundStrokes(canvas, 3.0);

            ui::setStroke(canvas, 0x292929u);
            canvas.beginPath();
            for (const float side : {-1.0f, 1.0f})
            {
                canvas.moveTo(4.0f, 3.5f * side);
                canvas.quadraticCurveTo(9.5f, (5.0f - pinch) * side, 15.0f,
                                        (2.5f - pinch) * side);
            }
            canvas.stroke();

            ui::setFill(canvas, bodyColor(attr, 0xC7A138u));
            ui::setStroke(canvas, rimColor(attr, 0xA1822Du));
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, 12.5f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::TermiteMound:
        case MobArt::TermiteEgg:
        case MobArt::AntEgg:
        case MobArt::FireAntEgg:
        {
            // Discs and nothing else, florr's colours. The mound is the ant
            // hole's three rings -- the full radius, two thirds and one third
            // of it, each a darker clay; an egg a shell with a pale yolk four
            // fifths its size. florr draws all three eggs with one painter:
            // the ant's and the termite's are the same colours, the fire
            // ant's a pinker pair. A summoned one is the yellow: a mound
            // ringed as gardn's ant hole cuts its rings from its base, an egg
            // a yellow yolk in that yellow's outline.
            const auto disc = [&canvas](std::uint32_t color, double r)
            {
                ui::setFill(canvas, color);
                canvas.beginPath();
                canvas.arc(0.0f, 0.0f, static_cast<float>(r), 0.0f, static_cast<float>(kTau));
                canvas.fill();
            };
            if (attr.pet && art == MobArt::TermiteMound)
            {
                disc(kPetBodyColor, attr.radius);
                disc(outlineOf(kPetBodyColor), attr.radius * 2 / 3);
                disc(ui::shade(kPetBodyColor, 0.6), attr.radius / 3);
            }
            else if (attr.pet)
            {
                disc(outlineOf(kPetBodyColor), attr.radius);
                disc(kPetBodyColor, attr.radius * 0.8);
            }
            else if (art == MobArt::TermiteMound)
            {
                disc(0xA39D43u, attr.radius);
                disc(0x858033u, attr.radius * 2 / 3);
                disc(0x605D28u, attr.radius / 3);
            }
            else if (art == MobArt::FireAntEgg)
            {
                disc(0xCFA995u, attr.radius);
                disc(0xFFD1B8u, attr.radius * 0.8);
            }
            else
            {
                disc(0xCFC295u, attr.radius);
                disc(0xFFF0B8u, attr.radius * 0.8);
            }
            break;
        }

        case MobArt::BeetleNazar:
        {
            // florr's nazar beetle, drawn for a radius of 40: the beetle's
            // mandibles closing on the claw beat, a rounder shell in the nazar
            // petal's blue inside a 7-wide ring of 0.9 of it, and the petal's
            // eye -- its three inner discs, turned its icon's one radian --
            // over the whole back at 2.5x the petal's size.
            static const Path2D mandibles[] = {
                svgPathData("M -10 15 Q 15 30 35 15 Q 15 20 -10 5 Z"),
                svgPathData("M -10 -15 Q 15 -30 35 -15 Q 15 -20 -10 -5 Z"),
            };
            static const Path2D shell = svgPathData("M0-39Q39-39 39 0 39 39 0 39-39 39-39 0-39-39 0-39Z");
            static const Path2D sclera = svgPathData(
                "M29.994 18c0 3.314-1.092 6.559-3.264 8.73s-5.417 2.798-8.73 2.798-6.089-1.096-8.261-3."
                "267S6.312 21.314 6.312 18s.9-6.445 3.071-8.617S14.686 5.608 18 5.608s6.203 1.846 8.375"
                " 4.017 3.619 5.061 3.619 8.375z");
            static const Path2D iris = svgPathData(
                "M25.871 18c0 4.418-3.453 8.112-7.871 8.112S10.261 22.418 10.261 18s3.321-7.785 7.739-7"
                ".785 7.871 3.367 7.871 7.785z");
            static const Path2D pupil = svgPathData(
                "M23.075 17.825c0 2.665-2.235 4.908-4.9 4.908s-4.732-2.243-4.732-4.908 2.067-4.835 4.73"
                "2-4.835 4.9 2.17 4.9 4.835z");

            canvas.save();
            const double s = attr.radius / 40.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            const double close = 0.2 * clawBeat(attr);
            ui::setFill(canvas, 0x333333u);
            ui::setStroke(canvas, 0x333333u);
            roundStrokes(canvas, 7.0);
            for (int i = 0; i < 2; ++i)
            {
                canvas.save();
                canvas.translate(35.0f, 0.0f);
                canvas.rotate(static_cast<float>(i == 0 ? -close : close));
                canvas.fill(mandibles[i]);
                canvas.stroke(mandibles[i]);
                canvas.restore();
            }

            const std::uint32_t base = bodyColor(attr, 0x1213BDu);
            ui::setFill(canvas, base);
            canvas.fill(shell);
            ui::setStroke(canvas, shadeOf(base, 0.9));
            canvas.stroke(shell);

            canvas.scale(2.5f, 2.5f);
            canvas.rotate(1.0f);
            canvas.scale(5.0f / 6.0f, 5.0f / 6.0f);
            canvas.translate(-18.0f, -18.0f);
            ui::setFill(canvas, 0xFFFFFFu);
            canvas.fill(sclera);
            ui::setFill(canvas, 0x88C9F9u);
            canvas.fill(iris);
            ui::setFill(canvas, 0x292F33u);
            canvas.fill(pupil);

            canvas.restore();
            break;
        }

        case MobArt::BeetleMummy:
        case MobArt::BeetlePharaoh:
        {
            // florr's pyramid beetles, one painter for both (0x1007213e0),
            // drawn for a radius of 40: the beetle's mandibles, its shell in
            // undead green with the seam and six dimples in 0.9 of it, and
            // three linen wraps laid over its back -- a document florr draws
            // at 1.53. The mandibles close 0.2 rad each on the claw beat. The
            // pharaoh wears its headdress over all that: a second document,
            // turned a quarter so its face looks along +x, at 1.5.
            static const Path2D mandibles[] = {
                svgPathData("M -10 15 Q 15 30 35 15 Q 15 20 -10 5 Z"),
                svgPathData("M -10 -15 Q 15 -30 35 -15 Q 15 -20 -10 -5 Z"),
            };
            static const Path2D shell = svgPathData("M0-30Q40-30 40 0 40 30 0 30-40 30-40 0-40-30 0-30Z");
            static const Path2D seam = svgPathData("M-20 0Q0 -3 20 0");
            static const Path2D wraps[] = {
                svgPathData("M45 33.833c-.626 0-1.24.01-1.846.026l13.965 40.98c2.832-.723 5.298-1.751 7.396"
                            "-3.094L51.718 34.193a59.444 59.444 0 0 0-6.718-.36z"),
                svgPathData("M49.226 33.97 39.37 75.917a61.55 61.55 0 0 0 5.63.248 70 70 0 0 0 2.542-.05l9."
                            "62-40.944c-2.385-.613-5.033-1.01-7.935-1.2Zm-9.002.035c-3.061.232-5.829.702-8."
                            "302 1.416l-5.545 36.865c2.19 1.25 4.747 2.187 7.664 2.827z"),
                svgPathData("m61.92 36.837-3.44 37.621c2.796-.847 5.207-2.014 7.22-3.525.432-.324.837-.669 "
                            "1.23-1.023l2.472-27.038a16.881 16.881 0 0 0-3.701-3.804 20.818 20.818 0 0 0-3."
                            "781-2.23zm-35.268.727c-.833.459-1.621.956-2.352 1.504a16.794 16.794 0 0 0-4.47"
                            "8 5.02L25.5 71.754c2.456 1.569 5.412 2.709 8.87 3.434z"),
            };
            static const Path2D headdress[] = {
                svgPathData("M76.268 34.156c-.106-.968-.57-2.98-1.031-4.398C69.47 28.2 62.569 27.441 55 27."
                            "441c-7.569 0-14.47.76-20.237 2.317-.462 1.419-.925 3.43-1.03 4.398 5.5-1.312 1"
                            "2.892-2.25 21.267-2.25s15.768.938 21.268 2.25zM70.87 67.272c1.01-1.167 1.953-2"
                            ".605 2.704-4.075-4.813.125-12.2.375-18.575.375s-13.762-.25-18.575-.375c.751 1."
                            "47 1.695 2.908 2.704 4.075 3.665.375 8.746.578 15.871.578s12.206-.203 15.871-."
                            "578z"),
                svgPathData("m68.56 28.38.127 4.4m-9.124-5.243V32m-18.124-3.62-.126 4.4m9.124-5.243V32m8.12"
                            "6 31.55-.065 4.282m7.313-4.423-.377 4.243M51.437 63.55l.065 4.282M44.19 63.41l"
                            ".377 4.243"),
                svgPathData("M74.117 42.219c1.804 1.648 4.011 8.675 4.633 12.345.393 2.325-.242 3.375-1.255"
                            " 4.45-1.014 1.075-2.286 2.073-2.838 3.337l-1.255 2.868c-.584 1.333-1.112 3.543"
                            "-2.717 3.568l-3.073.049-.701-10.125c-2.57.322-7.322.655-11.911.655-4.59 0-9.34"
                            "1-.333-11.91-.655l-.702 10.125-3.073-.049c-1.605-.025-2.133-2.235-2.717-3.568l"
                            "-1.255-2.868c-.552-1.264-1.824-2.262-2.838-3.337-1.013-1.075-1.648-2.125-1.255"
                            "-4.45.622-3.67 2.829-10.697 4.633-12.345 1.804-1.648 9.209-5.214 19.117-5.214 "
                            "9.908 0 17.313 3.566 19.117 5.214z"),
                svgPathData("M76.646 47.002c.439 1.18.845 2.443 1.19 3.662l-7.262.398 1.506-3.757zm2.02 7.1"
                            "1c.029.152.06.31.084.452.225 1.328.112 2.237-.213 2.975l-11.285.56 1.904-3.497"
                            "ZM76 60.513c-.552.572-1.05 1.165-1.344 1.836l-.535 1.226-6.851.315-.217-3.12zm"
                            "-2.963 5.615c-.483 1.243-1.077 2.638-2.351 2.658l-3.075.049-.181-2.62zM57.162 "
                            "37.066c1.596.084 3.117.255 4.545.49L59.1 59.284a108.01 108.01 0 0 1-3.098.074z"
                            "m8.557 1.37c1.79.49 3.354 1.052 4.648 1.619l-5.644 18.884c-.913.081-1.932.154-"
                            "3.026.22zm-32.365 8.566a49.122 49.122 0 0 0-1.19 3.662l7.262.398-1.506-3.757zm"
                            "-2.02 7.11c-.029.152-.06.31-.084.452-.225 1.328-.112 2.237.213 2.975l11.285.56"
                            "-1.904-3.497ZM34 60.513c.552.572 1.05 1.165 1.344 1.836l.535 1.226 6.851.315.2"
                            "17-3.12zm2.963 5.615c.483 1.243 1.077 2.638 2.351 2.658l3.075.049.181-2.62zm15"
                            ".875-29.063a41.228 41.228 0 0 0-4.545.49L50.9 59.284c1.017.039 2.054.064 3.098"
                            ".074zm-8.557 1.37a34.169 34.169 0 0 0-4.648 1.619l5.644 18.884c.913.081 1.932."
                            "154 3.026.22z"),
                svgPathData("m35.883 42.219 5.101 12.734M74.117 42.22l-5.101 12.734"),
                svgPathData("m42.866 61.927-.478 6.909-3.073-.049c-1.605-.025-2.133-2.235-2.717-3.568l-1.25"
                            "5-2.868c-.552-1.264-1.824-2.262-2.838-3.337-1.013-1.075-1.648-2.125-1.255-4.45"
                            ".622-3.67 2.829-10.697 4.633-12.345 1.804-1.648 9.209-5.214 19.117-5.214 9.908"
                            " 0 17.313 3.566 19.117 5.214 1.804 1.648 4.011 8.675 4.633 12.345.393 2.325-.2"
                            "42 3.375-1.255 4.45-1.014 1.075-2.286 2.073-2.838 3.337l-1.255 2.868c-.584 1.3"
                            "33-1.112 3.543-2.717 3.568l-3.073.049-.478-6.909"),
                svgPathData("m66.91 58.71.224 3.217 1.426-1.313.456-5.66c-2.939.264-8 .727-14.016.727-6.017"
                            " 0-11.077-.463-14.016-.728l.456 5.66 1.426 1.314.223-3.216c2.57.322 7.322.655 "
                            "11.911.655 4.59 0 9.341-.333 11.91-.655z"),
                svgPathData("M49.944 54.185c.086 1.106 1.655 2.928 2.324 3.558.669.63 1.961 1.623 2.732 1.6"
                            "23.77 0 2.063-.993 2.732-1.623.67-.63 2.238-2.452 2.324-3.558.086-1.106-1.345-"
                            "4.35-5.056-4.35-3.711 0-5.142 3.244-5.056 4.35z"),
                svgPathData("M52.19 52.2c0-1.047.849-2.366 2.81-2.366s2.81 1.319 2.81 2.365c0 1.047-1.51 2."
                            "578-2.81 2.578s-2.81-1.531-2.81-2.578z"),
                svgPathData("M52.773 53.554c.393 4.564 1.16 5.812 2.227 5.812s1.834-1.248 2.227-5.812"),
            };

            canvas.save();
            const double s = attr.radius / 40.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            const double close = 0.2 * clawBeat(attr);
            ui::setFill(canvas, 0x333333u);
            ui::setStroke(canvas, 0x333333u);
            roundStrokes(canvas, 7.0);
            for (int i = 0; i < 2; ++i)
            {
                canvas.save();
                canvas.translate(35.0f, 0.0f);
                canvas.rotate(static_cast<float>(i == 0 ? -close : close));
                canvas.fill(mandibles[i]);
                canvas.stroke(mandibles[i]);
                canvas.restore();
            }

            const std::uint32_t base = bodyColor(attr, 0x83B05Du);
            const std::uint32_t mark = shadeOf(base, 0.9);
            ui::setFill(canvas, base);
            canvas.fill(shell);
            ui::setStroke(canvas, mark);
            canvas.stroke(shell);
            canvas.stroke(seam);
            ui::setFill(canvas, mark);
            constexpr float kDimples[6][2] = {{-17, -12}, {-17, 12}, {0, -15}, {0, 15}, {17, -12}, {17, 12}};
            for (const auto &d : kDimples)
            {
                canvas.beginPath();
                canvas.arc(d[0], d[1], 5.0f, 0.0f, static_cast<float>(kTau));
                canvas.fill();
            }

            canvas.save();
            canvas.transform(1.53f, 0.0f, 0.0f, 1.53f, -69.15f, -84.15f);
            for (const Path2D &wrap : wraps)
            {
                paintSvgParts({{&wrap, 0xE5DAA1u, 0xB7AE81u, 2.333f, true, true, false}});
            }
            canvas.restore();

            if (art == MobArt::BeetlePharaoh)
            {
                canvas.transform(0.0f, -1.5f, 1.5f, 0.0f, -67.5f, 82.5f);
                paintSvgParts({
                    {&headdress[0], 0xFFDC06u, 0xCCB005u, 1.366f, false, true, false},
                    {&headdress[1], kNoPaint, 0xCCB005u, 1.366f, false, false, false},
                    {&headdress[2], 0x2F39B1u, kNoPaint, 0.0f, false, false, false},
                    {&headdress[3], 0xFFDC06u, kNoPaint, 0.0f, false, false, false},
                    {&headdress[4], kNoPaint, 0x262E8Eu, 1.366f, false, false, false},
                    {&headdress[5], kNoPaint, 0x262E8Eu, 1.366f, true, true, false},
                    {&headdress[6], 0xFFDC06u, 0xCCB005u, 1.366f, false, true, false},
                    {&headdress[7], 0xFFDC06u, 0xCCB005u, 1.366f, false, false, false},
                    {&headdress[8], kNoPaint, 0xCCB005u, 1.366f, false, false, false},
                    {&headdress[9], kNoPaint, 0xCCB005u, 1.366f, false, false, false},
                });
            }

            canvas.restore();
            break;
        }

        case MobArt::Tomb:
        {
            // florr's tomb (0x1007209e0): a sarcophagus, one document drawn
            // for a radius of 40 at 0.95 and turned a quarter so its head
            // lies along +x -- the wood, its red bands, the lid's rim, the
            // folded arms, the face and the ankh held on the chest, the ankh
            // outlined before it is filled. A summon's wood and rim are the
            // yellow and its outline, as every pet's body is.
            static const Path2D tomb[] = {
                svgPathData("M21.15 61.565c0-13.98 2.715-23.554 7.144-29.99C31.085 11.502 41.481 6.45 55 6."
                            "45s23.915 5.052 26.706 25.125c4.43 6.436 7.144 16.01 7.144 29.99 0 34.01-16.03"
                            "9 41.985-33.85 41.985s-33.85-7.975-33.85-41.985z"),
                svgPathData("M60 17.498a5 5 0 1 1-10 0 5 5 0 0 1 10 0zM22.289 47.381c-.43 2.406-.74 5.016-."
                            "928 7.826h13.907c.712-3.06 1.761-5.67 3.152-7.826zm-1.127 15.041a90.2 90.2 0 0"
                            " 0 .381 7.826h12.719a63.037 63.037 0 0 1 0-7.826zm1.465 15.043c.61 2.902 1.4 5"
                            ".499 2.344 7.826H38.42c-1.39-2.156-2.44-4.766-3.152-7.826Zm65.084-30.084c.43 2"
                            ".406.74 5.016.928 7.826H74.732c-.712-3.06-1.761-5.67-3.152-7.826Zm1.127 15.041"
                            "a90.2 90.2 0 0 1-.381 7.826H75.738a63.037 63.037 0 0 0 0-7.826zm-1.465 15.043c"
                            "-.61 2.902-1.4 5.499-2.344 7.826H71.58c1.39-2.156 2.44-4.766 3.152-7.826z"),
                svgPathData("M88.85 61.565c0-13.98-2.715-23.554-7.144-29.99C78.915 11.502 68.519 6.45 55 6."
                            "45s-23.915 5.052-26.706 25.125c-4.43 6.436-7.144 16.01-7.144 29.99 0 34.01 16."
                            "039 41.985 33.85 41.985s33.85-7.975 33.85-41.985z"),
                svgPathData("M65.084 49.596c6.263-11.343 5.904-21.337-1.077-29.981 2.54 8.803.679 18.876-5."
                            "585 30.22zm-20.168 0c-6.263-11.343-5.904-21.337 1.077-29.981-2.54 8.803-.679 1"
                            "8.876 5.585 30.22z"),
                svgPathData("M55 39.669c13.333 0 20 8.89 20 26.667 0 17.778-6.667 26.666-20 26.666s-20-8.88"
                            "8-20-26.666 6.667-26.667 20-26.667z"),
                svgPathData("M50.113 58.463c.018 3.216 1.849 5.523 2.718 7.344-2.915-.12-5.896-.537-9.123-1"
                            ".26l.029 4.952c3.442-.814 6.65-1.268 9.808-1.382.87 4.49-.532 9.686-1.96 14.74"
                            "2l6.83.042c-1.428-5.056-2.83-10.254-1.96-14.743 3.159.114 6.366.57 9.808 1.383"
                            "l.029-4.954c-3.227.723-6.208 1.14-9.123 1.26.87-1.82 2.7-4.128 2.718-7.344.027"
                            "-4.8-2.277-8.717-4.887-8.733-2.61.016-4.914 3.893-4.887 8.693zm4.888-5.592c1.3"
                            "34.007 2.599 2.441 2.582 5.411-.017 2.97-1.248 5.35-2.583 5.342-1.335.008-2.56"
                            "6-2.413-2.583-5.383-.016-2.97 1.249-5.362 2.584-5.37z"),
            };
            // Broken open (florr's second document, the branch its flag
            // picks): the same shell outline, filled with the dark of an
            // empty coffin inside its wall.
            static const Path2D hollow = svgPathData(
                "M74.885 35.465c3.946 5.541 6.569 13.069 6.569 25.105 0 29.282-12.72 35.62-26.454 35."
                "62-13.733 0-26.454-6.338-26.454-35.62 0-12.036 2.624-19.564 6.57-25.105C37.268 18.183"
                " 44.576 13.65 55 13.65s17.733 4.533 19.885 21.815z");
            const std::uint32_t wood = bodyColor(attr, 0xA88642u);
            const std::uint32_t rim = rimColor(attr, 0x886D35u);

            canvas.save();
            const double s = attr.radius / 40.0;
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            canvas.transform(0.0f, 0.95f, -0.95f, 0.0f, 52.25f, -52.25f);
            if (attr.opened)
            {
                paintSvgParts({
                    {&tomb[2], wood, rim, 4.667f, false, false, false},
                    {&hollow, 0x655027u, rim, 4.667f, false, false, false},
                });
                canvas.restore();
                break;
            }
            paintSvgParts({
                {&tomb[0], wood, kNoPaint, 0.0f, false, false, false},
                {&tomb[1], 0x884826u, kNoPaint, 0.0f, false, false, true},
                {&tomb[2], kNoPaint, rim, 4.667f, false, false, false},
                {&tomb[3], rim, rim, 4.667f, false, true, false},
                {&tomb[4], wood, rim, 4.667f, false, false, false},
                {&tomb[5], wood, rim, 6.667f, true, true, true},
            });
            canvas.restore();
            break;
        }

        case MobArt::Titan:
        {
            constexpr double kArtRadius = 27.35;
            constexpr int kTeeth = 20;
            constexpr double kToothRoot = 25.53;
            /// Half the angle a tooth's flat top spans. Its flanks run from
            /// there straight down to the root, halfway to the next tooth.
            constexpr double kToothTopHalf = 3.0 * kPi / 180.0;
            constexpr double kDiscRadius = 21.9;
            constexpr std::uint32_t kCog = 0x535353u;
            constexpr std::uint32_t kDisc = 0x666666u;
            constexpr std::uint32_t kInk = 0x111111u;
            constexpr std::uint32_t kGlint = 0xEEEEEEu;
            /// The brow over the left eye, outer end then inner (the right is
            /// its mirror): the eye shows only below this line, the scowl.
            constexpr Vec2 kBrowOuter{-10.14, -11.47};
            constexpr Vec2 kBrowInner{-1.38, -5.83};
            constexpr double kEyeX = 7.0;
            constexpr double kEyeY = -5.0;
            constexpr double kEyeRadius = 3.0;
            constexpr double kEyeStretch = 2.0;

            const double s = attr.radius / kArtRadius;
            canvas.save();
            canvas.scale(static_cast<float>(s), static_cast<float>(s));

            // Filled only, so the outline is left open: fill closes it.
            ui::setFill(canvas, kCog);
            canvas.beginPath();
            const double pitch = kTau / kTeeth;
            for (int i = 0; i < kTeeth; ++i)
            {
                const double spoke = pitch * i;
                const Vec2 top0 = Vec2::fromAngle(spoke - kToothTopHalf, kArtRadius);
                const Vec2 top1 = Vec2::fromAngle(spoke + kToothTopHalf, kArtRadius);
                const Vec2 root = Vec2::fromAngle(spoke + pitch * 0.5, kToothRoot);
                if (i == 0)
                    canvas.moveTo(static_cast<float>(top0.x), static_cast<float>(top0.y));
                else
                    canvas.lineTo(static_cast<float>(top0.x), static_cast<float>(top0.y));
                canvas.lineTo(static_cast<float>(top1.x), static_cast<float>(top1.y));
                canvas.lineTo(static_cast<float>(root.x), static_cast<float>(root.y));
            }
            canvas.fill();
            ui::setFill(canvas, kDisc);
            canvas.fillCircle(0.0f, 0.0f, static_cast<float>(kDiscRadius));

            // The glints travel as a flower's pupils do.
            Vec2 gaze = attr.gaze;
            if (gaze.lengthSq() > 1.0)
                gaze = gaze * (1.0 / gaze.length());
            const Vec2 glint{gaze.x * kFlowerEyeTravelX, gaze.y * kFlowerEyeTravelY};

            for (const double side : {-1.0, 1.0})
            {
                const double ex = side * kEyeX;
                // Everything below is clipped under the brow: the line run on
                // past both ends, and down well below the eye.
                const Vec2 outer{-side * kBrowOuter.x, kBrowOuter.y};
                const Vec2 inner{-side * kBrowInner.x, kBrowInner.y};
                const Vec2 run = (inner - outer) * 0.5;
                const Vec2 from = outer - run;
                const Vec2 to = inner + run;
                const float below = static_cast<float>(kEyeY + 12.0);
                canvas.save();
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(from.x), static_cast<float>(from.y));
                canvas.lineTo(static_cast<float>(to.x), static_cast<float>(to.y));
                canvas.lineTo(static_cast<float>(to.x), below);
                canvas.lineTo(static_cast<float>(from.x), below);
                canvas.clip();

                ui::setFill(canvas, kInk);
                canvas.beginPath();
                canvas.ellipse(static_cast<float>(ex), static_cast<float>(kEyeY),
                               static_cast<float>(kEyeRadius),
                               static_cast<float>(kEyeRadius * kEyeStretch), 0.0f, 0.0f,
                               static_cast<float>(kTau));
                canvas.fill();
                // The glint, inside the socket.
                canvas.save();
                canvas.clip();
                ui::setFill(canvas, kGlint);
                canvas.fillCircle(static_cast<float>(ex + glint.x),
                                  static_cast<float>(kEyeY + glint.y),
                                  static_cast<float>(kEyeRadius));
                canvas.restore();
                // A hairline round the socket, in the stretched frame like the
                // socket, and outside the socket's clip so both halves show.
                // Closed, or the stroke's two butt ends leave a hairline gap
                // where the circle starts.
                canvas.save();
                canvas.translate(static_cast<float>(ex), static_cast<float>(kEyeY));
                canvas.scale(1.0f, static_cast<float>(kEyeStretch));
                ui::setStroke(canvas, kInk);
                canvas.setLineWidth(0.5f);
                canvas.beginPath();
                canvas.arc(0.0f, 0.0f, static_cast<float>(kEyeRadius), 0.0f,
                           static_cast<float>(kTau));
                canvas.closePath();
                canvas.stroke();
                canvas.restore();
                canvas.restore();
            }

            roundStrokes(canvas, 1.5);
            ui::setStroke(canvas, kInk);
            canvas.beginPath();
            canvas.moveTo(-6.0f, 10.0f);
            canvas.quadraticCurveTo(0.0f, 5.0f, 6.0f, 10.0f);
            canvas.stroke();

            canvas.restore();
            break;
        }

        case MobArt::Moon:
        {
            // gardn's moon petal (Client/Assets/Petal.cc): a grey disc, its
            // outline stroked UNDER the fill so only the outer half shows, and
            // ten craters scattered over a square one crater-reach wider than
            // it, seeded, stroked, filled nonzero and clipped to the disc.
            //
            // One picture at every size, magnified: gardn draws it at a radius
            // of 50, and a moon of any other radius is that drawing scaled --
            // craters, outlines and all -- so an apex moon's craters are six
            // times a common one's (the user's call, 2026-10-04: the craters
            // grow with the moon rather than multiplying at one size).
            //
            // The seed is rysteria_gardn's own (`id * 274633 + 284562`, its
            // PetalID::kMoon being 40), so every moon is the reference's moon
            // crater for crater, and the angle the server rolls for each one
            // on the ground is what tells two apart.
            //
            // One departure: gardn moves to each crater's CENTRE before its
            // arc, which strokes a radius from the centre to the rim on every
            // crater. Moved to the rim instead, so a crater is just a crater.
            constexpr double kGardnMoonRadius = 50.0;
            constexpr int kCraters = 10;
            constexpr std::uint32_t kRysteriaMoonSeed = 40u * 274633u + 284562u;
            const double reach = kGardnMoonRadius + 10.0;
            SeedGenerator gen(kRysteriaMoonSeed);

            canvas.save();
            const float scale = static_cast<float>(attr.radius / kGardnMoonRadius);
            canvas.scale(scale, scale);
            ui::setFill(canvas, attr.baseColor);
            ui::setStroke(canvas, 0x6D6D6Du);
            canvas.setLineWidth(5.0f);
            canvas.beginPath();
            canvas.arc(0.0f, 0.0f, static_cast<float>(kGardnMoonRadius), 0.0f,
                       static_cast<float>(kTau));
            canvas.stroke();
            canvas.fill();
            canvas.clip();

            ui::setFill(canvas, 0x999999u);
            ui::setStroke(canvas, 0x7C7C7Cu);
            canvas.setLineWidth(3.0f);
            canvas.beginPath();
            for (int i = 0; i < kCraters; ++i)
            {
                const double x = gen.binext() * reach;
                const double y = gen.binext() * reach;
                const double r = gen.binext() * 10.0 + 10.0;
                // A crater wholly off the disc is clipped away to nothing: the
                // draws are spent on the ones that show. Its three rolls are
                // still taken, so the rest land where gardn puts them.
                const double clear = kGardnMoonRadius + r + 1.5;
                if (x * x + y * y >= clear * clear)
                    continue;
                canvas.moveTo(static_cast<float>(x + r), static_cast<float>(y));
                canvas.arc(static_cast<float>(x), static_cast<float>(y), static_cast<float>(r),
                           0.0f, static_cast<float>(kTau));
            }
            canvas.stroke();
            canvas.fill();
            canvas.restore();
            break;
        }

        case MobArt::Dice:
        {
            // florr's dice petal (render 0x1006f4530, petal id 67): a white
            // 20-unit square, its outline the same square stroked 3 wide with
            // round joins in the body's 0.9 shade (#CFCFCF), then the face's
            // pips, #777777 discs of radius 2.2 on a 4-unit grid -- florr's
            // face table, copied pip for pip. Turned 0.9 rad (florr's
            // 51.5662 degrees) on top of whatever turn the caller gives it.
            //
            // A picture (no entity) is florr's icon: face five, still. In the
            // world florr re-rolls the face every 700 ms and, when the roll
            // lands on a different face, sets a spin of 2 pi that decays by
            // e^(-0.013388613 dt) per ms -- the dice tumbles onto it. florr
            // keeps that as per-petal state; here it is a pure function of
            // the clock: the roll for each 700 ms window is a hash of the
            // window and the petal's id (offset by the id so a ring of dice
            // does not tumble in step), and the spin is how long ago the
            // current window began, if its face differs from the last one.
            //
            // Sized so the square spans 20 of 24 units across the radius --
            // the size of the SVG it replaced.
            constexpr double kDesign = 12.0;
            constexpr double kHalf = 10.0;
            constexpr double kPip = 2.2;
            constexpr double kTurn = 0.9;
            constexpr double kRollMs = 700.0;
            constexpr double kSpinDecayPerMs = 0.013388613078852581;
            struct Pip
            {
                float x, y;
            };
            struct Face
            {
                int count;
                Pip pips[6];
            };
            static constexpr Face kFaces[6] = {
                {1, {{0, 0}}},
                {2, {{-4, -4}, {4, 4}}},
                {3, {{-4, -4}, {0, 0}, {4, 4}}},
                {4, {{-4, -4}, {-4, 4}, {4, 4}, {4, -4}}},
                {5, {{0, 0}, {-4, -4}, {-4, 4}, {4, 4}, {4, -4}}},
                {6, {{-4, 0}, {4, 0}, {-4, -4}, {-4, 4}, {4, 4}, {4, -4}}},
            };

            int face = 4;
            double spin = 0.0;
            if (attr.inWorld)
            {
                const auto roll = [&](std::int64_t window) {
                    std::uint64_t h = static_cast<std::uint64_t>(window) * 0x9E3779B97F4A7C15ull ^
                                      (static_cast<std::uint64_t>(attr.seed) << 32);
                    h ^= h >> 31;
                    h *= 0xBF58476D1CE4E5B9ull;
                    h ^= h >> 29;
                    return static_cast<int>(h % 6u);
                };
                const double t = attr.clockMs + (attr.seed % 997u) * (kRollMs / 997.0);
                const double windowStart = std::floor(t / kRollMs);
                const auto window = static_cast<std::int64_t>(windowStart);
                face = roll(window);
                if (face != roll(window - 1))
                    spin = kTau * std::exp(-kSpinDecayPerMs * (t - windowStart * kRollMs));
            }

            canvas.save();
            const float scale = static_cast<float>(attr.radius / kDesign);
            canvas.scale(scale, scale);
            canvas.rotate(static_cast<float>(kTurn + spin));

            ui::setFill(canvas, 0xFFFFFFu);
            canvas.fillRect(static_cast<float>(-kHalf), static_cast<float>(-kHalf),
                            static_cast<float>(2 * kHalf), static_cast<float>(2 * kHalf));
            ui::setStroke(canvas, shadeOf(0xFFFFFFu, 0.9));
            roundStrokes(canvas, 3.0);
            canvas.strokeRect(static_cast<float>(-kHalf), static_cast<float>(-kHalf),
                              static_cast<float>(2 * kHalf), static_cast<float>(2 * kHalf));

            ui::setFill(canvas, 0x777777u);
            canvas.beginPath();
            const Face &pips = kFaces[face];
            for (int i = 0; i < pips.count; ++i)
            {
                const Pip &p = pips.pips[i];
                canvas.moveTo(p.x + static_cast<float>(kPip), p.y);
                canvas.arc(p.x, p.y, static_cast<float>(kPip), 0.0f, static_cast<float>(kTau));
            }
            canvas.fill();
            canvas.restore();
            break;
        }

        case MobArt::Bean:
        {
            // florr's bean petal (client.wasm render func 6135, petal id 117;
            // the native client predates it). One SVG path for the bean; two
            // discs centred (-5.5, 0), r 5 and r 3.5, each intersected with
            // the bean (a hilum cut off by the bean's inner edge); the bean
            // outlined 2.5 wide with round joins in the body's 0.9 shade.
            // Fills: body #F5D9B5, hilum #675633, its spot #FFF0E3.
            //
            // A picture is florr's icon, turned 1 rad. In the world florr
            // spins the bean 0.3 rad/s from a random start angle kept on the
            // petal; here the start is a hash of the petal's id.
            //
            // The dice's scale (kDesign 12 per unit of size; the bean is size
            // 0.7, florr's radius 7 against basic's 10), so the two keep
            // florr's proportions to each other in the world and on a tile.
            // The art is about 26 tall, so it overhangs the hit circle, as it
            // does in florr.
            constexpr double kDesign = 12.0 * 0.7;
            constexpr double kIconTurn = 1.0;
            constexpr double kSpinPerMs = 0.3 / 1000.0;
            constexpr std::uint32_t kBody = 0xF5D9B5u;
            constexpr std::uint32_t kHilum = 0x675633u;
            constexpr std::uint32_t kSpot = 0xFFF0E3u;
            static const Path2D bean = svgPathData(
                "M4.99 9.23c-.85 1.12-1.86 2-3.1 2.58-1.66.78-3.38.97-5.17.54-.65-.16-1.25-.43-1.82-.78"
                "-.33-.2-.66-.41-.96-.66-.7-.58-1.27-1.26-1.57-2.14-.27-.8-.26-1.6-.1-2.42.17-.88.51-1.7"
                ".92-2.49.36-.7.72-1.4.97-2.16.23-.69.36-1.38.28-2.11-.05-.48-.19-.94-.37-1.39-.21-.52"
                "-.45-1.02-.69-1.52-.4-.82-.68-1.67-.77-2.59-.12-1.17.08-2.27.67-3.3.46-.81 1.1-1.44 1.87"
                "-1.95.85-.56 1.77-.96 2.77-1.15 1.49-.28 2.91-.05 4.26.64.49.25.95.55 1.38.9.79.65 1.46"
                " 1.41 2.02 2.27.86 1.31 1.4 2.75 1.77 4.27.31 1.27.47 2.57.49 3.88.03 1.99-.24 3.94-.89"
                " 5.83-.32.94-.73 1.84-1.25 2.69-.22.37-.46.72-.69 1.04Z");

            double turn = kIconTurn;
            if (attr.inWorld)
            {
                std::uint64_t h = static_cast<std::uint64_t>(attr.seed) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 29;
                turn = static_cast<double>(h % 6283u) / 1000.0 + attr.clockMs * kSpinPerMs;
            }

            canvas.save();
            const float scale = static_cast<float>(attr.radius / kDesign);
            canvas.scale(scale, scale);
            canvas.rotate(static_cast<float>(turn));

            ui::setFill(canvas, kBody);
            canvas.fill(bean);
            canvas.save();
            canvas.clip(bean);
            ui::setFill(canvas, kHilum);
            canvas.beginPath();
            canvas.arc(-5.5f, 0.0f, 5.0f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            ui::setFill(canvas, kSpot);
            canvas.beginPath();
            canvas.arc(-5.5f, 0.0f, 3.5f, 0.0f, static_cast<float>(kTau));
            canvas.fill();
            canvas.restore();
            ui::setStroke(canvas, shadeOf(kBody, 0.9));
            roundStrokes(canvas, 2.5);
            canvas.stroke(bean);
            canvas.restore();
            break;
        }

        case MobArt::Assembler:
        {
            // florr's assembler (render 0x100724d40, mob id 75): a machine on
            // a tread, every part an SVG path string of florr's in a 200-unit
            // box centred on the body, scaled so a radius of 90 of those units
            // is the hitbox -- the tread's ends. Fills first, then each part's
            // outline as a round-capped stroke (florr's getFillPath).
            //
            // Two things move. The gears turn on the mob's own clock, 0.003
            // rad/ms, the lower one the other way (this+0xc). The two dial
            // needles twitch: assemblerNeedle.
            constexpr double kDesign = 90.0;
            static const Path2D housing = svgPathData("M150 55h29v85h-29z");
            static const Path2D gear = svgPathData(
                "M5.478 2.21Q6.442-.059 5.518-2.345 4.596-4.632 2.328-5.596T-2.227-5.637Q-4.514-4."
                "714-5.477-2.446-6.442-.178-5.519 2.109-4.596 4.396-2.328 5.359-.06 6.323 2.227 5."
                "401 4.514 4.478 5.477 2.21ZM17.424 4.533 15.406 9.283Q15.296 9.54 15.026 9.703 14"
                ".754 9.865 14.479 9.799L10.266 8.716Q9.369 9.698 8.604 10.308 8.898 11.696 9.639 "
                "14.234 9.744 14.582 9.626 14.86 9.507 15.138 9.224 15.27 8.31 15.816 6.124 16.68 "
                "3.937 17.545 3.466 17.345 3.21 17.236 2.992 16.916L1.022 13.351Q-.129 13.443-1.27"
                "1 13.336-2.851 16.101-3.583 17.053-3.988 17.588-4.608 17.324L-9.358 15.306Q-9.658"
                " 15.178-9.805 14.901-9.953 14.624-9.856 14.336L-8.782 10.145Q-9.685 9.357-10.372 "
                "8.535L-14.362 9.542Q-14.657 9.644-14.978 9.507-15.278 9.38-15.413 9.045-17.073 5."
                "46-17.416 3.95-17.475 3.672-17.356 3.394-17.248 3.137-16.976 2.974-16.464 2.661-1"
                "5.28 2.015-14.096 1.369-13.484.998-13.607-.318-13.461-1.493L-17.131-3.736Q-17.391"
                "-3.897-17.467-4.195-17.543-4.492-17.424-4.77L-15.406-9.52Q-15.296-9.777-15.026-9."
                "94-14.754-10.103-14.501-10.045L-10.266-8.953Q-9.548-9.81-8.596-10.567-8.933-12.15"
                "-9.63-14.493-9.735-14.841-9.626-15.097-9.535-15.311-9.224-15.507-8.34-16.042-6.13"
                "9-16.912T-3.467-17.582Q-3.189-17.465-3.001-17.132L-1.021-13.588Q.129-13.68 1.271-"
                "13.574 2.851-16.338 3.583-17.29 3.987-17.825 4.608-17.562L9.358-15.543Q9.658-15.4"
                "16 9.805-15.139 9.952-14.861 9.855-14.574L8.782-10.382Q9.685-9.594 10.372-8.772L1"
                "4.382-9.77Q14.657-9.881 14.978-9.745 15.256-9.627 15.422-9.304 17.1-5.584 17.407-"
                "4.166 17.484-3.931 17.357-3.631 17.247-3.374 16.976-3.211 16.464-2.899 15.28-2.25"
                "3 14.096-1.606 13.484-1.235 13.585.071 13.47 1.235L17.13 3.498Q17.39 3.658 17.467"
                " 3.956 17.542 4.254 17.424 4.532Z");
            static const Path2D axles = svgPathData(
                "M174.264 80.946c.642-1.513.656-3.03.04-4.555-.614-1.525-1.678-2.608-3.19-3.251-1."
                "512-.643-3.03-.656-4.555-.041s-2.608 1.679-3.25 3.191c-.643 1.512-.657 3.03-.042 "
                "4.555.615 1.524 1.68 2.608 3.191 3.25 1.512.643 3.03.657 4.555.042 1.525-.616 2.6"
                "08-1.68 3.25-3.191zM174.058 114.079c-.01 1.643-.6 3.042-1.77 4.197-1.169 1.156-2."
                "575 1.729-4.218 1.719-1.643-.01-3.042-.6-4.197-1.77-1.156-1.17-1.728-2.575-1.719-"
                "4.218.01-1.643.6-3.042 1.77-4.198 1.17-1.155 2.575-1.728 4.218-1.718 1.643.01 3.0"
                "42.6 4.198 1.77 1.155 1.169 1.728 2.575 1.718 4.218z");
            static const Path2D tread = svgPathData(
                "M63 10h74c1.662 0 3 1.338 3 3v174c0 1.662-1.338 3-3 3H63c-1.662 0-3-1.338-3-3V13c"
                "0-1.662 1.338-3 3-3z");
            static const Path2D links = svgPathData(
                "M60 21.495h11.536l7.54-4.995h41.847l7.541 4.995H140m-80 15h11.536l7.54-4.995h41.8"
                "47l7.541 4.995H140m-80 130h11.536l7.54-4.995h41.847l7.541 4.995H140m-80 15h11.536"
                "l7.54-4.995h41.847l7.541 4.995H140");
            static const Path2D body = svgPathData(
                "M57 40V21H26c-2.77 0-5 2.23-5 5v148c0 2.77 2.23 5 5 5h31v-19h86v19h31c2.77 0 5-2."
                "23 5-5v-39h-21V40Z");
            static const Path2D lamp =
                svgPathData("M104 150.125a4 4 0 0 1-4 4 4 4 0 0 1-4-4 4 4 0 0 1 4-4 4 4 0 0 1 4 4z");
            static const Path2D rivets = svgPathData(
                "M151.4 68a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4 2.4 2.4 0 0 1 2.4-2.4 2.4 2"
                ".4 0 0 1 2.4 2.4zm-98 0a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4 2.4 2.4 0 0 1"
                " 2.4-2.4 2.4 2.4 0 0 1 2.4 2.4Zm98 64a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4"
                " 2.4 2.4 0 0 1 2.4-2.4 2.4 2.4 0 0 1 2.4 2.4zm-98 0a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4"
                " 0 0 1-2.4-2.4 2.4 2.4 0 0 1 2.4-2.4 2.4 2.4 0 0 1 2.4 2.4Zm-20-101a2.4 2.4 0 0 1"
                "-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4 2.4 2.4 0 0 1 2.4-2.4 2.4 2.4 0 0 1 2.4 2.4Zm0 138"
                "a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4 2.4 2.4 0 0 1 2.4-2.4 2.4 2.4 0 0 1 "
                "2.4 2.4zm138 0a2.4 2.4 0 0 1-2.4 2.4 2.4 2.4 0 0 1-2.4-2.4 2.4 2.4 0 0 1 2.4-2.4 "
                "2.4 2.4 0 0 1 2.4 2.4z");
            static const Path2D port = svgPathData("M17 108.625h25v30H17Z");
            static const Path2D plug = svgPathData("M34 114.625h8v18h-8z");
            static const Path2D pins = svgPathData(
                "M25 129.625a2 2 0 0 1-2 2 2 2 0 0 1-2-2 2 2 0 0 1 2-2 2 2 0 0 1 2 2zm0-6a2 2 0 0 1"
                "-2 2 2 2 0 0 1-2-2 2 2 0 0 1 2-2 2 2 0 0 1 2 2zm0-6a2 2 0 0 1-2 2 2 2 0 0 1-2-2 2"
                " 2 0 0 1 2-2 2 2 0 0 1 2 2zm6 12a2 2 0 0 1-2 2 2 2 0 0 1-2-2 2 2 0 0 1 2-2 2 2 0 "
                "0 1 2 2zm0-6a2 2 0 0 1-2 2 2 2 0 0 1-2-2 2 2 0 0 1 2-2 2 2 0 0 1 2 2zm0-6a2 2 0 0"
                " 1-2 2 2 2 0 0 1-2-2 2 2 0 0 1 2-2 2 2 0 0 1 2 2z");
            static const Path2D seams = svgPathData("M21 65h21m0 33H21");
            static const Path2D dials = svgPathData(
                "M37 74.25a5.5 5.5 0 1 1-11 0 5.5 5.5 0 0 1 11 0zm0 14.5a5.5 5.5 0 1 1-11 0 5.5 "
                "5.5 0 0 1 11 0z");
            static const Path2D cab = svgPathData("M143 16h43v43h-43z");
            static const Path2D panel = svgPathData(
                "M42 59h116v82H42Zm138.5-21.5a16 16 0 0 1-16 16 16 16 0 0 1-16-16 16 16 0 0 1 16-"
                "16 16 16 0 0 1 16 16z");
            static const Path2D hole = svgPathData(
                "M174.5 37.5a10 10 0 0 1-10 10 10 10 0 0 1-10-10 10 10 0 0 1 10-10 10 10 0 0 1 10 "
                "10z");

            // florr's own fills and edges, as captured: its edges are its
            // fills at 0.8 or 0.81, rounded its own way, so they are written
            // out rather than derived.
            constexpr std::uint32_t kHousing = 0x666666u, kHousingEdge = 0x525252u;
            constexpr std::uint32_t kGear = 0x8A826Eu, kGearEdge = 0x706959u;
            constexpr std::uint32_t kTread = 0x4D4D4Du, kTreadEdge = 0x3E3E3Eu;
            constexpr std::uint32_t kBody = 0x999999u, kBodyEdge = 0x7A7A7Au;
            constexpr std::uint32_t kLamp = 0x00FF00u, kLampEdge = 0x00CC00u;
            constexpr std::uint32_t kPin = 0x333333u;
            constexpr std::uint32_t kDial = 0xE5E5E5u;
            constexpr std::uint32_t kNeedle = 0xFF0000u;
            constexpr double kGearRate = 0.003;

            const auto part = [&canvas](const Path2D &path, std::uint32_t fill,
                                        std::uint32_t edge, double width)
            {
                ui::setFill(canvas, fill);
                canvas.fill(path);
                ui::setStroke(canvas, edge);
                roundStrokes(canvas, width);
                canvas.stroke(path);
            };
            const auto edgeOnly = [&canvas](const Path2D &path, std::uint32_t edge, double width)
            {
                ui::setStroke(canvas, edge);
                roundStrokes(canvas, width);
                canvas.stroke(path);
            };

            canvas.save();
            const float s = static_cast<float>(attr.radius / kDesign);
            canvas.scale(s, s);
            canvas.translate(-100.0f, -100.0f);

            part(housing, kHousing, kHousingEdge, 3.5);
            const double turn = std::fmod(attr.clockMs * kGearRate, kTau);
            const Vec2 gears[] = {{168.786, 78.736}, {168.106, 114.079}};
            for (int i = 0; i < 2; ++i)
            {
                canvas.save();
                canvas.translate(static_cast<float>(gears[i].x), static_cast<float>(gears[i].y));
                canvas.rotate(static_cast<float>(i == 0 ? turn : -turn));
                part(gear, kGear, kGearEdge, 3.25);
                canvas.restore();
            }
            part(axles, kGear, kGearEdge, 3.25);
            part(tread, kTread, kTreadEdge, 3.5);
            edgeOnly(links, kTreadEdge, 3.5);
            part(body, kBody, kBodyEdge, 3.5);
            part(lamp, kLamp, kLampEdge, 2.0);
            ui::setFill(canvas, kBodyEdge);
            canvas.fill(rivets);
            part(port, kBody, kBodyEdge, 3.5);
            part(plug, kBody, kBodyEdge, 3.5);
            ui::setFill(canvas, kPin);
            canvas.fill(pins);
            edgeOnly(seams, kBodyEdge, 3.5);
            part(dials, kDial, kPin, 2.0);
            ui::setStroke(canvas, kNeedle);
            roundStrokes(canvas, 2.0);
            for (int dial = 0; dial < 2; ++dial)
            {
                canvas.save();
                canvas.translate(31.5f, dial == 0 ? 74.25f : 88.75f);
                canvas.rotate(static_cast<float>(assemblerNeedle(attr.seed, dial, attr.clockMs)));
                canvas.beginPath();
                canvas.moveTo(0.0f, 0.0f);
                canvas.lineTo(3.05f, 0.0f);
                canvas.stroke();
                canvas.restore();
            }
            part(cab, kBody, kBodyEdge, 3.5);
            edgeOnly(panel, kBodyEdge, 3.5);
            part(hole, 0x000000u, kBodyEdge, 3.5);
            canvas.restore();
            break;
        }

        case MobArt::Flower:
        {
            // Only the stand-in: with a world renderer present its flower
            // code paints these (SpriteCache::setRendererPainter). A flower at
            // rest in the mob's own colour, in the radius-25 art space.
            const double s = attr.radius / 25.0;
            canvas.save();
            canvas.scale(static_cast<float>(s), static_cast<float>(s));
            ui::setFill(canvas, outlineOf(attr.baseColor));
            canvas.fillCircle(0.0f, 0.0f, 26.5f);
            ui::setFill(canvas, attr.baseColor);
            canvas.fillCircle(0.0f, 0.0f, 23.5f);
            paintFlowerEyes(canvas, 0.0, 0.0);
            ui::setStroke(canvas, 0x222222u);
            canvas.setLineWidth(1.5f);
            canvas.setLineCap("round");
            canvas.beginPath();
            canvas.moveTo(-6.0f, 10.0f);
            canvas.quadraticCurveTo(0.0f, 14.5f, 6.0f, 10.0f);
            canvas.stroke();
            canvas.restore();
            break;
        }

        case MobArt::Garbage: // no petals to build it from: paintGarbagePile
        case MobArt::None:
            break;
        default:
            assert(!"Mob art not covered!");
        }
    }

    void paintGarbagePile(Canvas &canvas, std::uint32_t seed, double diameter,
                          const std::vector<std::uint16_t> &petals,
                          const GarbagePetalPainter &paintPetal)
    {
        if (petals.empty() || !paintPetal || diameter <= 0.0)
            return;

        // Hashed rather than used raw: ids are small and consecutive, and the
        // picks below read the seed's low six digits as a fraction of the
        // petal list, so raw ids would build every pile out of the first few
        // petals. The browser build seeded on where the mob stood, which
        // reshuffled it on every push.
        std::uint32_t h = seed * 374761393u + 0x6A5Du * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        const double hashed = static_cast<double>(h ^ (h >> 16)) / 4294967296.0;
        const long long pileSeed = static_cast<long long>(hashed * 2147483648.0);

        const int count = 5 + static_cast<int>(((pileSeed % 5) + 5) % 5);
        const double maxRadius = (diameter * 0.5) * 0.8;
        for (int i = 0; i < count; ++i)
        {
            const long long petalSeed =
                ((pileSeed + i * 1000LL) % 1000000LL + 1000000LL) % 1000000LL;
            const std::size_t pick = static_cast<std::size_t>(
                static_cast<double>(petalSeed) / 1000000.0 * static_cast<double>(petals.size()));
            const std::uint16_t petal = petals[std::min(pick, petals.size() - 1)];

            const double angle = static_cast<double>(i) / count * kTau;
            const double radius =
                maxRadius * (0.7 + static_cast<double>(petalSeed % 300) / 1000.0);
            const double x = std::cos(angle) * radius;
            const double y = std::sin(angle) * radius + (i % 3) * 3.0;
            const double rotation = static_cast<double>(petalSeed % 360) * kPi / 180.0;
            const double size = diameter * (0.6 + static_cast<double>(petalSeed % 200) / 1000.0);
            paintPetal(canvas, petal, x, y, size, rotation);
        }
    }

} // namespace flix
