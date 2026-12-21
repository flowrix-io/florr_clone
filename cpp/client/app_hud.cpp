// The HUD: the flower's own corner, the squad's bars under it, the boss bars
// across the top, and an admin's announcement under those.
//
// While this client steers another player's flower (the admin dashboard's
// control), the snapshot's self block describes THAT flower, and so does the
// corner here: its name, its health, its level. That is the flower on the
// screen and under the controls, so it is the one to show. What describes
// this account instead is read from the profile -- the shop's balance, the
// talent card's numbers -- and the loadout bar, which would mix the two, is
// taken off the screen for the length of it (MenuSystem::drawLoadoutBar).
//
// The bar painters are the reason this file is worth reading. The XP bar is
// not a generic inset bar: it is drawn as non-overlapping rings punched out of
// one path, so that every pixel is blended with the world exactly once and the
// layer comes out flat rather than muddy (hudBar). The health bars -- the
// flower's own, a squadmate's, a boss's -- are rysteria_gardn's bar in the
// plates they always had, the one bar every health readout in the game shares
// (ui::healthBar), which keeps to the same rule under this layer's alpha.

#include "client/boost_view.h"
#include "client/afk_view.h"
#include "client/app.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "client/ease.h"
#include "client/ui/draw.h"
#include "client/ui/menu_style.h"
#include "client/ui/menu_theme.h"
#include "client/ui/name_style.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/universal_cue.h"
#include "shared/game/config.h"

namespace flix {

using namespace flix::ui;

namespace {

// Absolute pixel anchors, exactly as the reference's are. Nothing in this
// block is derived from the viewport or from the icon strip: the browser lays
// it out at fixed coordinates and never reflows it, so deriving it here would
// put it somewhere the reference never has it.
constexpr double kFlowerCentreX = 60.0;
/// The flower's ART radius, the space drawFlowerBody() is authored in. The
/// body's rim lands at 26.5/25 of it, so the drawn disc is 31.8 across the
/// middle -- which is what the reference's avatar measures.
constexpr double kHudFlowerRadius = 30.0;
/// The disc the layout has to clear, rim included.
constexpr double kHudFlowerBody = kHudFlowerRadius * (26.5 / 25.0);
constexpr double kHudBarWidth = 186.0;
constexpr double kHudBarHeight = 24.0;
constexpr double kHudBarX = kFlowerCentreX + 44.0;    // 104, clear of the flower's rim
constexpr double kHudHealthY = 98.0;
/// The avatar sits on the HEALTH bar's centre line, not between the two bars:
/// the XP bar is the narrower strip tucked under it.
constexpr double kFlowerCentreY = kHudHealthY + kHudBarHeight * 0.5;   // 110
constexpr double kHudXpWidth = 163.0;
constexpr double kHudXpHeight = 12.0;
/// Centred under the health bar rather than sharing its left edge.
constexpr double kHudXpX = kHudBarX + (kHudBarWidth - kHudXpWidth) * 0.5;
constexpr double kHudXpY = kHudHealthY + kHudBarHeight + 12.0;   // 134
/// The mana bar is NOT here. It stands under the flower itself --
/// WorldRenderer::drawSelfManaBar -- which is why this block goes straight from
/// the XP bar to the avatar.
/// How far the health bar's black plate stands out past its fill.
constexpr double kHudPlatePad = 6.0;
/// The plate runs back to the flower's CENTRE, so its rounded left cap is
/// hidden behind the disc and the bar meets the flower along a straight edge
/// with no crescent of background between them. Stopping it at the rim leaves
/// the cap's arc showing, which is a bar that floats beside the flower rather
/// than plugging into it.
constexpr double kHudPlateLeft = kHudBarX - kFlowerCentreX;
/// How far the XP bar's black plate stands out past its fill.
constexpr double kHudXpPad = 3.0;
/// The nameplate written across the health bar, and the level across the XP
/// bar under it.
constexpr double kHudNameSize = 22.0;
constexpr double kHudLevelSize = 14.0;

/// An admin's announcement (drawAdminAnnouncement), drawn as
/// rysteria_gardn's game messages ("Disconnected with code ...",
/// Client/Game.cc): one 16 px white line in an HContainer padded 5 on a
/// 0x40000000 plate rounded 5, centred with its top edge at y = 50. It
/// shows for gardn's 6 s round-end banner time, fading in over the first
/// 0.3 s and out over the last 0.6 s. The plate is as wide as its text.
constexpr double kAnnouncementSeconds = 6.0;
constexpr double kAnnouncementFadeInSeconds = 0.3;
constexpr double kAnnouncementFadeOutSeconds = 0.6;
/// The plate's top edge with nothing above it; under the boss bars when
/// there are some.
constexpr double kAnnouncementTop = 50.0;
constexpr double kAnnouncementGap = 12.0;
constexpr double kAnnouncementPad = 5.0;
constexpr double kAnnouncementTextSize = 16.0;
constexpr double kAnnouncementRadius = 5.0;
constexpr std::uint32_t kAnnouncementFill = 0x000000u;
constexpr double kAnnouncementFillAlpha = 64.0 / 255.0;
/// A boss bar's damage share while the loot rule would pay for it.
constexpr std::uint32_t kDamageShareGold = 0xFFD700u;

/// The reference's `formatNumber`: one decimal place and a suffix past a
/// thousand, and the exact integer while ALT is held.
std::string formatNumber(double value, bool raw) {
    return raw ? ui::formatWhole(value) : ui::formatCompact(value);
}

/// The XP bar: an oversized black pill with the fill sitting flush inside it.
///
/// Deliberately not a generic inset bar (the old ui::bar, since removed as
/// unused), which insets the fill by its own outline width and clamps the
/// fraction to the bar; the reference does neither, so a bar that is somehow
/// over-full overhangs its plate there and has to here, and a one-pixel
/// sliver of XP still shows as a rounded cap.
/// The plate is punched out where the fill covers it rather than drawn whole
/// and painted over. Under the HUD's layer alpha those are NOT the same
/// picture: a fill laid over a plate that is already blended with the world
/// blends with the PLATE as well and comes out muddy, which is what a bar
/// drawn the obvious way looks like once it is see-through. Nothing in this
/// painter overlaps anything else, so every pixel is blended with the world
/// exactly once -- the flattened layer the reference composites.
void hudBar(Canvas& canvas, double x, double y, double w, double h, double fillWidth,
            std::uint32_t colour, double pad = 2.0) {
    const float radius = static_cast<float>(h * 0.5);
    // The hole is clamped to the plate; an over-full bar still overhangs it,
    // and the overhang is simply outside the shape being punched.
    const double hole = clamp(fillWidth, 0.0, w);

    Path2D plate;
    plate.roundRect(static_cast<float>(x - pad), static_cast<float>(y - pad),
                    static_cast<float>(w + pad * 2.0), static_cast<float>(h + pad * 2.0),
                    static_cast<float>(radius + pad));
    if (hole > 0) {
        plate.roundRect(static_cast<float>(x), static_cast<float>(y),
                        static_cast<float>(hole), static_cast<float>(h), radius);
    }
    setFill(canvas, kInk);
    canvas.fill(plate, hole > 0 ? "evenodd" : "nonzero");

    if (fillWidth <= 0) return;
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(x), static_cast<float>(y),
                     static_cast<float>(fillWidth), static_cast<float>(h), radius);
    setFill(canvas, colour);
    canvas.fill();
}

/// A flower's health bar in this block: rysteria's bar (ui::healthBar) along
/// the fill box (x, y, w, h), in an oversized black plate that runs back to
/// the avatar's centre (kHudPlateLeft).
///
/// `fill` is the colour of the health, which is what invulnerability tints;
/// the shield line is always white.
void flowerBar(Canvas& canvas, double x, double y, double w, double h, const HealthBarEase& ease,
               std::uint32_t fill, double scale) {
    const double pad = kHudPlatePad * scale;
    const double left = kHudPlateLeft * scale;
    HealthBar bar;
    bar.x = x;
    bar.y = y;
    bar.width = w;
    bar.height = h;
    bar.plateX = x - left;
    bar.plateY = y - pad;
    bar.plateWidth = w + left + pad;
    bar.plateHeight = h + pad * 2.0;
    bar.plateRadius = h * 0.5 + pad;
    bar.plateColour = kInk;
    bar.health = ease.health;
    bar.lag = ease.lag;
    bar.shield = ease.shield;
    bar.fill = fill;
    healthBar(canvas, bar);
}

/// The white pointer that rides on a ring around a squadmate's avatar, aimed
/// at where that flower actually is. `angle` is the bearing from the viewer.
/// `ring` is the radius it rides at before `scale`; the boss bars' icon is a
/// square plate, wider across its corners than the squad's round avatar.
void squadArrow(Canvas& canvas, double centreX, double centreY, double angle, double scale,
                double ringRadius = 42.0) {
    const double ring = ringRadius * scale;
    const double length = 20.0 * scale;
    const double width = 16.0 * scale;

    canvas.save();
    canvas.translate(static_cast<float>(centreX + std::cos(angle) * ring),
                     static_cast<float>(centreY + std::sin(angle) * ring));
    canvas.rotate(static_cast<float>(angle));
    canvas.beginPath();
    canvas.moveTo(static_cast<float>(length * 0.5), 0);
    canvas.lineTo(static_cast<float>(-length * 0.5), static_cast<float>(-width * 0.5));
    canvas.lineTo(static_cast<float>(-length * 0.5), static_cast<float>(width * 0.5));
    canvas.closePath();
    setFill(canvas, kPaper);
    canvas.fill();
    setStroke(canvas, kInk);
    canvas.setLineWidth(static_cast<float>(3.0 * scale));
    canvas.setLineJoin("round");
    canvas.stroke();
    canvas.restore();
}

} // namespace

/// The reference's `drawFlower` with its default face, in a space whose origin
/// is the flower's centre.
///
/// Only the fallback: the plain yellow face drawHudFlower draws when the
/// flower's body is not in the stream -- a squadmate between a death and a
/// respawn, or the frames before the first snapshot. The avatar proper is the
/// body itself, drawn by the world's own painter
/// (WorldRenderer::drawFlowerBody). With no body there is no colour, face,
/// skin or equipment to show, which is why this takes nothing but a colour
/// and the face's numbers.
void drawFlowerFace(Canvas& canvas, std::uint32_t colour, double radius, double eyeX,
                    double eyeY, double mouth) {
    setFill(canvas, shade(colour, 0.8));
    canvas.fillCircle(0, 0, static_cast<float>(radius * (26.5 / 25.0)));
    setFill(canvas, colour);
    canvas.fillCircle(0, 0, static_cast<float>(radius * (23.5 / 25.0)));

    canvas.save();
    // The face is authored against a radius-25 flower; everything below is in
    // that space, which is why the eye and mouth numbers can be the
    // reference's own literals.
    const float scale = static_cast<float>(radius / 25.0);
    canvas.scale(scale, scale);

    // The eye whites are filled, then used as the clip for the pupils AND for
    // their own outline, so only the inner half of that outline survives --
    // which is what gives the eye its heavy upper lid.
    Path2D eyes;
    eyes.ellipse(-7.0f, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
    eyes.moveTo(10.2f, -4.8f);
    eyes.ellipse(7.0f, -4.8f, 3.2f, 6.5f, 0, 0, static_cast<float>(kTau));
    canvas.save();
    setFill(canvas, kInk);
    canvas.fill(eyes);
    canvas.clip(eyes);
    setFill(canvas, kPaper);
    canvas.beginPath();
    canvas.arc(static_cast<float>(-7.0 + eyeX), static_cast<float>(-4.8 + eyeY), 3.0f, 0,
               static_cast<float>(kTau));
    canvas.fill();
    canvas.beginPath();
    canvas.arc(static_cast<float>(7.0 + eyeX), static_cast<float>(-4.8 + eyeY), 3.0f, 0,
               static_cast<float>(kTau));
    canvas.fill();
    canvas.setLineWidth(1.0f);
    setStroke(canvas, kInk);
    canvas.stroke(eyes);
    canvas.restore();

    canvas.save();
    setStroke(canvas, 0x222222u);
    canvas.setLineWidth(1.5f);
    canvas.setLineCap("round");
    canvas.beginPath();
    canvas.moveTo(-6.0f, 10.0f);
    canvas.quadraticCurveTo(0.0f, static_cast<float>(mouth), 6.0f, 10.0f);
    canvas.stroke();
    canvas.restore();

    canvas.restore();
}


void App::drawHud(Canvas& canvas, double time) {
    const SelfState& self = net_.view().self();
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& npc = entry.second;
        if (npc.kind != net::EntityKind::Npc || npc.typeIndex >= content().mobCount() ||
            content().mob(npc.typeIndex).npc.service != NpcService::Casino ||
            distance(self.position, npc.position) - npc.radius > kNpcServiceReach) continue;
        TextStyle style;
        style.align = Align::Centre;
        style.size = 16;
        text(canvas, "Hel Casino: open chat and type /casino", window_.width() * 0.5, 190, style);
        break;
    }
    // ALT swaps every abbreviated number on this surface for its exact value,
    // and reveals the other players on the minimap.
    const bool altHeld = window_.keyDown(Key::LeftAlt) || window_.keyDown(Key::RightAlt);

    // Invulnerability rides in the replicated state bits of the player's own
    // body rather than in SelfState, so the flag is read back off the entity.
    bool invulnerable = false;
    const auto selfEntity = net_.view().entities().find(self.netId);
    if (selfEntity != net_.view().entities().end()) {
        invulnerable = (selfEntity->second.state & net::StateInvulnerable) != 0;
    }
    if (wasInvulnerable_ && !invulnerable) invulEndedAt_ = time;
    wasInvulnerable_ = invulnerable;

    std::uint32_t healthColour = kHealth;
    if (selfEntity != net_.view().entities().end() &&
        (selfEntity->second.equipFlags & EquipCorruptionHarmless) != 0) {
        healthColour = kCorruptionHarmlessHealth;
    } else if (invulnerable) {
        healthColour = kInvulnerableHealth;
    } else if (invulEndedAt_ >= 0 && time - invulEndedAt_ < kInvulnerableFadeSeconds) {
        // Linear, per channel, and the in-world plate's own fade rather than a
        // copy of it. The reference eases this not at all, and a curve here
        // would be visible against an in-world bar that does not.
        healthColour = invulnerableFadeColor(time - invulEndedAt_);
    }

    // The whole block goes down as ONE see-through layer. Everything between
    // here and the restore -- plates, tracks, pills, names, avatars and every
    // squad row -- is drawn so that no two of its shapes overlap, which is
    // what lets a plain global alpha stand in for compositing the group.
    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(kHudLayerAlpha));

    // Both strings are written ACROSS their bar rather than beside it, which
    // is why they are centred on a middle baseline: the reference's HUD reads
    // the flower's name, not its hit points, and its level, not its XP.
    TextStyle label;
    label.size = kHudNameSize;
    label.align = Align::Centre;
    label.baseline = Baseline::Middle;

    const double health = std::max(0.0, self.health);
    // The view eases it from SelfState's exact health, with the shield off the
    // player's own body record -- the same field every other flower's bar reads.
    flowerBar(canvas, kHudBarX, kHudHealthY, kHudBarWidth, kHudBarHeight,
              net_.view().selfHealthBar(), healthColour, 1.0);
    // ALT is the only way to the exact figures now that the plate carries the
    // name: it is already what every other abbreviated number on this surface
    // answers to, so there is nowhere else a player would look for them.
    const std::string plate =
        altHeld
            ? formatNumber(std::round(health), true) + "/" + formatNumber(self.maxHealth, true)
            : (selfEntity != net_.view().entities().end() && !selfEntity->second.name.empty()
                   ? selfEntity->second.name
                   : std::string("Flower"));
    // The name in the style this flower wears; the figures stay plain.
    const std::uint8_t wornStyle =
        !altHeld && selfEntity != net_.view().entities().end() ? selfEntity->second.nameStyle
                                                                : kNoNameStyle;
    styledName(canvas, plate, kHudBarX + kHudBarWidth * 0.5, kHudHealthY + kHudBarHeight * 0.5, label,
               wornStyle, time);

    const LevelProgress progress = levelFromTotalXp(self.totalXp);
    hudBar(canvas, kHudXpX, kHudXpY, kHudXpWidth, kHudXpHeight,
           progress.xpForNext > 0 ? progress.xpIntoLevel / progress.xpForNext * kHudXpWidth : 0.0,
           kXpBar, kHudXpPad);
    TextStyle levelLabel = label;
    levelLabel.size = kHudLevelSize;
    text(canvas,
         altHeld ? "Lvl " + std::to_string(progress.level) + " - " +
                       formatNumber(progress.xpIntoLevel, true) + "/" +
                       formatNumber(progress.xpForNext, true)
                 : "Lvl " + std::to_string(progress.level),
         kHudXpX + kHudXpWidth * 0.5, kHudXpY + kHudXpHeight * 0.5, levelLabel);

    // The flower goes down LAST, so it covers the rounded left cap of the
    // health bar. Drawing it first would leave a black stub poking out of it.
    // No outline ring: the reference's avatar is the flower's own body, rim
    // and all, and a ring around it is not part of that picture.
    drawHudFlower(canvas, self.netId, kFlowerCentreX, kFlowerCentreY, kHudFlowerRadius, time);

    drawSquadHud(canvas, time);

    canvas.restore();

    // Solid, over the see-through HUD layer: it is a thing to click, not a
    // readout.
    drawSquadInvite(canvas);

    drawMinimap(canvas);

    const double bossBarsBottom = drawBossBars(canvas, altHeld);
    // Under the boss bars, which share the top of the screen with it and are
    // what the player is fighting.
    drawAdminAnnouncement(canvas, bossBarsBottom);
    drawUniversalAnnouncement(canvas, bossBarsBottom);
    drawTrialHud(canvas, time);
    drawWaveHud(canvas, time);

    // The farming boost, to five decimals, under the level bar.
    if (boost_view::known()) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "Boost %.5fx", boost_view::value());
        TextStyle boostStyle;
        boostStyle.size = 14;
        boostStyle.align = Align::Centre;
        boostStyle.baseline = Baseline::Middle;
        const double v = boost_view::value();
        boostStyle.fill = v > 1.000001 ? 0x8CF57Au : v < 0.999999 ? 0xFF7A7Au : 0xFFFFFFu;
        text(canvas, buf, kHudXpX + kHudXpWidth * 0.5, kHudXpY + kHudXpHeight + 14.0, boostStyle);
    }

    drawAfkCheck(canvas);

    // Over the HUD and under everything the menu system paints. A panel is the
    // one thing that takes the controls away, and it takes them away entirely
    // -- see touchControlsVisible -- so there is no case where a card lands on
    // a stick that is still answering for presses under it.
    if (touchControlsVisible()) mobile_.draw(canvas);

    // The loadout is NOT drawn here. The menu system's strip is the same set of
    // slots and is a live drop target; a second, inert copy of it a few pixels
    // away was two things that looked like one.
}

// The AFK check card (client/afk_view.h): a winding path on a grid, and a dot
// the player drags from its start to its end. Steps the drag as well as
// drawing it, so the card answers the frame it is drawn on.
void App::drawAfkCheck(Canvas& canvas) {
    if (!afk_view::active()) return;
    afk_view::State& afk = afk_view::state();
    constexpr double kCell = 34.0;
    const double gridW = afk_check::kCols * kCell;
    const double gridH = afk_check::kRows * kCell;
    const Rect card{window_.width() * 0.5 - (gridW + 40.0) * 0.5, 110.0, gridW + 40.0,
                    gridH + 96.0};
    afk.card = {card.x, card.y, card.w, card.h};
    const double gx = card.x + 20.0;
    const double gy = card.y + 66.0;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const std::string answer = afk_view::step({(mouse.x - gx) / kCell, (mouse.y - gy) / kCell},
                                              window_.mouseDown(MouseButton::Left),
                                              window_.mousePressed(MouseButton::Left),
                                              timeSeconds_);
    if (!answer.empty()) net_.sendChat(answer);

    const auto at = [&](afk_check::Point p) {
        return Vec2{gx + p.x * kCell, gy + p.y * kCell};
    };
    canvas.save();
    panelCard(canvas, card, PanelSkin{}, 4.0);
    TextStyle title = labelStyle(18.0, kPaper);
    title.align = Align::Centre;
    text(canvas, "AFK Check", card.x + card.w * 0.5, card.y + 24.0, title);
    TextStyle hint = labelStyle(12.0, kPaper);
    hint.align = Align::Centre;
    const int left = static_cast<int>(std::ceil(afk_view::secondsLeft(timeSeconds_)));
    const std::string line = afk.sent ? std::string("Checking...")
                                      : "Drag the dot to the end (" + std::to_string(left) + "s)";
    text(canvas, line, card.x + card.w * 0.5, card.y + 46.0, hint);

    // The board, then the path cut into it.
    ui::setFill(canvas, 0x3A3940u);
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(gx), static_cast<float>(gy), static_cast<float>(gridW),
                     static_cast<float>(gridH), 6.0f);
    canvas.fill();
    const bool failed = timeSeconds_ - afk.failedAt < 0.45;
    ui::setStroke(canvas, failed ? 0xE86A6Au : 0xD8CFAEu);
    canvas.setLineWidth(static_cast<float>(afk_check::kHalfWidth * 2.0 * kCell));
    canvas.setLineCap("round");
    canvas.setLineJoin("round");
    canvas.beginPath();
    for (std::size_t i = 0; i < afk.path.size(); ++i) {
        const Vec2 p = at(afk_check::centre(afk.path[i]));
        if (i == 0) canvas.moveTo(static_cast<float>(p.x), static_cast<float>(p.y));
        else canvas.lineTo(static_cast<float>(p.x), static_cast<float>(p.y));
    }
    canvas.stroke();

    // The finish, then the dot.
    const Vec2 end = at(afk_check::centre(afk.path.back()));
    ui::setFill(canvas, 0x7FD36Bu);
    canvas.beginPath();
    canvas.arc(static_cast<float>(end.x), static_cast<float>(end.y),
               static_cast<float>(kCell * 0.3), 0.0f, 6.2831853f);
    canvas.fill();
    const Vec2 dot = at(afk.dot);
    ui::setFill(canvas, afk.dragging ? 0xFFFFFFu : 0xF2D64Bu);
    ui::setStroke(canvas, 0x222222u);
    canvas.setLineWidth(3.0f);
    canvas.beginPath();
    canvas.arc(static_cast<float>(dot.x), static_cast<float>(dot.y),
               static_cast<float>(kCell * 0.24), 0.0f, 6.2831853f);
    canvas.fill();
    canvas.stroke();
    canvas.restore();
}

void App::drawHudFlower(Canvas& canvas, std::uint32_t netId, double centreX, double centreY,
                        double radius, double time) {
    canvas.save();
    canvas.translate(static_cast<float>(centreX), static_cast<float>(centreY));
    // The avatar is that flower, so it flashes when the flower is hit -- the
    // body's own tint, killing blow included, as the world draws it.
    const Color savedTint = canvas.colorTint();
    canvas.setColorTint(renderer_.hitTint(netId));
    const auto found = net_.view().entities().find(netId);
    if (found != net_.view().entities().end() && found->second.dead()) {
        // A dead flower's avatar is its corpse: dead eyes and a frown, turned
        // the way the body lies, as the death screen this was measured from
        // shows it.
        canvas.rotate(static_cast<float>(found->second.angle));
        canvas.scale(static_cast<float>(radius / 25.0), static_cast<float>(radius / 25.0));
        renderer_.drawDeadFlower(canvas, found->second.equipFlags, 5.0, time,
                                 found->second.equippedSkinId);
    } else if (found != net_.view().entities().end()) {
        // The world's own painter, not a HUD-local copy of it: the avatar
        // wears the flower's colour, face, antennae and skin because it IS
        // that flower, drawn small. Its art space is radius 25.
        canvas.scale(static_cast<float>(radius / 25.0), static_cast<float>(radius / 25.0));
        renderer_.drawFlowerBody(canvas, found->second, time);
    } else {
        // No body in the stream -- a squadmate between a death and a respawn,
        // or the player's own frame before the first snapshot lands.
        drawFlowerFace(canvas, 0xFFE763u, radius, 2.0 * (radius / 25.0), 0.0,
                       14.5 * (radius / 25.0));
    }
    canvas.setColorTint(savedTint);
    canvas.restore();
}

void App::drawSquadHud(Canvas& canvas, double time) {
    const SquadState& squad = net_.squad();
    if (!squad.inSquad) return;

    // Uniformly 80% of the main HUD and laid out the same way, which is what
    // the reference scales its own squad block to.
    constexpr double kScale = 0.8;
    /// Centre to centre between two rows, which is what the reference spaces
    /// them by: the avatars, not the bars, are what set the pitch, and a row
    /// whose member wears no guild tag still holds its place.
    constexpr double kRowPitch = 100.0 * kScale;
    const double barWidth = kHudBarWidth * kScale;
    const double barHeight = kHudBarHeight * kScale;
    const double barX = kFlowerCentreX + 40.0 * kScale;
    const double flowerRadius = kHudFlowerRadius * kScale;

    // The name written across the bar, in the main HUD's own nameplate style.
    TextStyle label;
    label.size = kHudNameSize * kScale;
    label.align = Align::Centre;
    label.baseline = Baseline::Middle;

    // The guild tag under the bar's left end, in the same cyan the plate under
    // a flower in the world uses -- it is the same tag, in the same brackets.
    TextStyle tag;
    tag.size = kHudNameSize * kScale;
    tag.fill = 0x27DADEu;
    tag.baseline = Baseline::Alphabetic;

    // Where the main HUD actually ends: the XP bar's plate, or the bottom of
    // the avatar, whichever hangs further down.
    const double hudBottom =
        std::max(kHudXpY + kHudXpHeight + kHudXpPad, kFlowerCentreY + kHudFlowerBody);
    double centreY = hudBottom + 78.0 * kScale;

    const Vec2 eye = net_.view().self().position;
    for (const SquadState::Member& member : squad.members) {
        if (member.netId == 0) continue;
        const auto found = net_.view().entities().find(member.netId);
        // A member whose body is not in this client's world has nothing to
        // draw a bar from. They are streamed however far away they are, so in
        // practice this is the moment between a death and a respawn.
        if (found == net_.view().entities().end()) continue;
        const RemoteEntity& body = found->second;
        if (body.isSelf()) continue;

        const double barY = centreY - barHeight * 0.5;
        const bool invulnerable = (body.state & net::StateInvulnerable) != 0;
        const bool harmless = (body.equipFlags & EquipCorruptionHarmless) != 0;
        flowerBar(canvas, barX, barY, barWidth, barHeight, body.healthBar,
                  harmless       ? kCorruptionHarmlessHealth
                  : invulnerable ? kInvulnerableHealth
                                 : kHealth,
                  kScale);
        styledName(canvas, member.name.empty() ? std::string("Squadmate") : member.name,
                   barX + barWidth * 0.5, centreY, label, body.nameStyle, time);

        if (!body.guildName.empty()) {
            text(canvas, "[" + body.guildName + "]", barX - 7.5 * kScale,
                 centreY + 40.0 * kScale, tag);
        }

        // The pointer first, so the avatar's rim covers the tail of an arrow
        // that happens to swing in over it.
        const Vec2 away = body.position - eye;
        if (away.x * away.x + away.y * away.y > 1.0) {
            squadArrow(canvas, kFlowerCentreX, centreY, std::atan2(away.y, away.x), kScale);
        }

        drawHudFlower(canvas, member.netId, kFlowerCentreX, centreY, flowerRadius, time);

        centreY += kRowPitch;
    }
}

App::SquadInviteLayout App::squadInviteLayout() const {
    // Under the HUD, left-aligned with the flower's rim: an invite can only
    // reach a player in no squad (SquadRoster::invite), so no squad rows ever
    // stand where it goes.
    const double hudBottom =
        std::max(kHudXpY + kHudXpHeight + kHudXpPad, kFlowerCentreY + kHudFlowerBody);
    SquadInviteLayout layout;
    layout.card = Rect{kFlowerCentreX - kHudFlowerRadius + 12.0, hudBottom + 18.0, 270.0, 116.0};
    constexpr double kButtonW = 96.0;
    constexpr double kButtonH = 30.0;
    constexpr double kButtonGap = 24.0;
    const double buttonsX = layout.card.x + (layout.card.w - (kButtonW * 2.0 + kButtonGap)) * 0.5;
    const double buttonsY = layout.card.bottom() - kButtonH - 16.0;
    layout.join = Rect{buttonsX, buttonsY, kButtonW, kButtonH};
    layout.ignore = Rect{buttonsX + kButtonW + kButtonGap, buttonsY, kButtonW, kButtonH};
    // Slid in from past the left edge: the whole card, buttons with it.
    const double shift = -(layout.card.right() + 8.0) * (1.0 - squadInviteSlide_);
    layout.card.x += shift;
    layout.join.x += shift;
    layout.ignore.x += shift;
    return layout;
}

bool App::squadInviteShown() const {
    const SquadInvite& invite = net_.squadInvite();
    return invite.waiting && wallClockMillis() < invite.expiresAtMillis &&
           !net_.squad().inSquad && !hudHidden_;
}

void App::drawSquadInvite(Canvas& canvas) {
    if (!squadInviteShown()) {
        squadInviteSlide_ = 0.0;
        return;
    }
    // A new invite slides in from the left over a third of a second, slowing
    // as it arrives (ease-out cubic) -- no overshoot.
    const SquadInvite& invite = net_.squadInvite();
    if (invite.expiresAtMillis != squadInviteSeen_) {
        squadInviteSeen_ = invite.expiresAtMillis;
        squadInviteShownAt_ = timeSeconds_;
    }
    constexpr double kSlideSeconds = 0.35;
    const double t = std::clamp((timeSeconds_ - squadInviteShownAt_) / kSlideSeconds, 0.0, 1.0);
    const double u = 1.0 - t;
    squadInviteSlide_ = 1.0 - u * u * u;
    const SquadInviteLayout layout = squadInviteLayout();
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};

    canvas.save();
    panelCard(canvas, layout.card, kSquadInviteSkin, 4.0);
    TextStyle title = labelStyle(17.0, kPaper);
    title.align = Align::Centre;
    text(canvas, "Squad Invite", layout.card.x + layout.card.w * 0.5, layout.card.y + 26.0,
         title);
    TextStyle from = labelStyle(13.0, kPaper);
    from.align = Align::Centre;
    text(canvas, "Invited by: " + net_.squadInvite().fromUsername,
         layout.card.x + layout.card.w * 0.5, layout.card.y + 50.0, from);

    ButtonStyle join;
    join.fill = kContinue;
    join.textSize = 14.0;
    join.outlineWidth = 4.0;
    button(canvas, layout.join, "Join", hit(layout.join, mouse), false, join);
    ButtonStyle ignore;
    ignore.fill = 0x5A5861u;
    ignore.textSize = 14.0;
    ignore.outlineWidth = 4.0;
    button(canvas, layout.ignore, "Ignore", hit(layout.ignore, mouse), false, ignore);
    canvas.restore();
}

bool App::pressSquadInvite() {
    if (!squadInviteShown() || !window_.mousePressed(MouseButton::Left)) return false;
    const Vec2 mouse{window_.mouseX(), window_.mouseY()};
    const SquadInviteLayout layout = squadInviteLayout();
    if (!hit(layout.card, mouse)) return false;
    // A panel or the tutorial over the card has the press.
    if (menus_.capturesMouse(mouse) || tutorial_.capturesMouse(mouse)) return false;
    // The same commands a typed answer sends, so the server's checks -- the
    // squad still has room, the two of them still share a biome -- and its
    // replies in chat are exactly the typed ones.
    if (hit(layout.join, mouse)) {
        net_.sendChat("/squad-accept");
        net_.squadInvite() = SquadInvite{};
    } else if (hit(layout.ignore, mouse)) {
        net_.sendChat("/squad-decline");
        net_.squadInvite() = SquadInvite{};
    }
    return true;
}

NearbyNpc App::nearbyNpc(Vec2 self) const {
    // Measured from the flower the player SEES against the NPC's skin, which
    // is what they walked up to. The server measures the body it simulates
    // and allows kNpcServiceSlack on top, so a panel opened here is never
    // refused for the frame of easing between the two.
    NearbyNpc nearest;
    double nearestGap = kNpcServiceReach;
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Npc) continue;
        const NpcService service = content().mob(entity.typeIndex).npc.service;
        if (service == NpcService::None || service == NpcService::Casino) continue;
        const double gap = distance(self, entity.position) - entity.radius;
        if (gap > nearestGap) continue;
        nearest = {service, entity.typeIndex, entity.rarity, entity.npcRecipe};
        nearestGap = gap;
    }
    return nearest;
}

double App::drawBossBars(Canvas& canvas, bool altHeld) {
    // Super, eternal and apex only. An ultra is a big mob, not a boss: it wears
    // the ordinary bar under its body, which is also where its name is.
    // A pet is somebody's summon and a target dummy is a permanent DPS-test
    // fixture, so neither earns the screen-top bar whatever tier it wears.
    // A centipede or a leech is one boss however many bodies it drags: the
    // head wears the bar and the segments behind it none.
    // In a prestige biome a super is ordinary stock, not a boss
    // (shared/game/prestige.h), and keeps only the bar under its body.
    const bool prestige = worldMaps_.isPrestige(net_.view().realm());
    // The waves raise supers by the dozen from wave 200; none of them is a
    // boss. Trial Grounds share that otherwise-unused realm, but their Super+
    // enemies are deliberate bosses and keep the normal screen-top bars.
    if (net_.view().realm() == kWavesRealm && net_.trial().phase == TrialPhase::Idle) {
        return 0.0;
    }
    std::vector<const RemoteEntity*> bosses;
    const Rect view = camera_.visibleWorld();
    for (const auto& entry : net_.view().entities()) {
        const RemoteEntity& entity = entry.second;
        if (entity.kind != net::EntityKind::Mob) continue;
        if (entity.rarity != Rarity::Super && entity.rarity != Rarity::Eternal &&
            entity.rarity != Rarity::Apex && entity.rarity != Rarity::Universal) {
            continue;
        }
        if (prestige && entity.rarity == Rarity::Super) continue;
        if ((entity.spawnFlags & net::SpawnIsPet) != 0) continue;
        const MobConfig& config = content().mob(entity.typeIndex);
        if (config.id == "target_dummy" || config.chainBody) continue;

        // The same generous test the browser build makes: the drawn size plus
        // a buffer of at least 100 units, so a boss keeps its bar until it is
        // well clear of the edge rather than losing it mid-fight.
        const double visualScale = config.visualScale > 0 ? config.visualScale : 1.0;
        const double size = entity.radius * 2.0 * visualScale;
        const double margin = size * 0.5 + std::max(size, 100.0);
        if (entity.position.x + margin < view.left() || entity.position.x - margin > view.right() ||
            entity.position.y + margin < view.top() || entity.position.y - margin > view.bottom()) {
            continue;
        }
        bosses.push_back(&entity);
    }
    if (bosses.empty()) return 0.0;
    // Rarest first, so when more bosses are on screen than there are rows the
    // apexes and eternals keep theirs. The entity table is unordered, so the
    // netId tiebreak is what stops two bosses of one tier trading rows from
    // frame to frame.
    std::sort(bosses.begin(), bosses.end(), [](const RemoteEntity* a, const RemoteEntity* b) {
        if (a->rarity != b->rarity) return a->rarity > b->rarity;
        return a->netId < b->netId;
    });
    /// No more rows than this, however many bosses are in view: past it the
    /// stack would bury the top of the screen.
    constexpr std::size_t kMaxBossBars = 4;
    if (bosses.size() > kMaxBossBars) bosses.resize(kMaxBossBars);

    constexpr double kBarWidth = 400.0;
    constexpr double kBarHeight = 34.0;
    /// The plate the bar rides in: a charcoal pill standing this far out past
    /// it on every side, which is what the name and the tier overlap.
    constexpr double kBarPad = 8.0;
    constexpr double kNameSize = 33.0;
    constexpr double kTierSize = 20.0;
    /// The name's baseline sits just INSIDE the plate's top edge and the tier
    /// just below its bottom one, so both bite into the bar rather than
    /// floating clear of it.
    constexpr double kNameDrop = 4.0;
    constexpr double kTierDrop = 12.0;
    constexpr double kRowSpacing = 88.0;
    /// Where the fill's top edge lands on the first row. The block above it is
    /// the name, which is why this is not a plain margin.
    constexpr double kTopMargin = 108.0;
    const double centreX = window_.width() * 0.5;
    /// The mob on the bar's right end is the squad HUD's avatar at 1.5x:
    /// the squad's 80% scale times 1.5, for the body and for the pointer on
    /// the ring around it alike.
    constexpr double kIconScale = 0.8 * 1.5;
    constexpr double kIconRadius = kHudFlowerRadius * kIconScale;
    const Vec2 eye = net_.view().self().position;
    /// How much of each boss this flower and its squad have dealt. The server
    /// resends it every quarter second while the fight is on; silence means
    /// it ended (the mob died, or this flower did), or the line lagged.
    const MobDamageBoardState& damage = net_.mobDamageBoard();
    const bool damageFresh = renderClockMillis() - damage.receivedAtMillis <= 1500.0;

    // One see-through layer, like the block in the corner. ui::healthBar
    // clips the fill apart from its plate so the two never blend into each
    // other.
    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(kHudLayerAlpha));

    for (std::size_t i = 0; i < bosses.size(); ++i) {
        const RemoteEntity& boss = *bosses[i];
        const double barY = kTopMargin + static_cast<double>(i) * kRowSpacing;

        // Max health is not on the wire -- only the fraction is -- so it is
        // recomputed from the same config the server sized the mob from. The
        // two cannot disagree: nothing scales a mob's pool after it spawns.
        const double maxHealth = boss.rarity == Rarity::Universal
                                     ? content().universalMobStats(boss.typeIndex).health
                                     : content().mobStats(boss.typeIndex, boss.rarity).health;
        const double health = std::max(0.0, clamp(boss.healthFraction, 0.0, 1.0) * maxHealth);
        HealthBar bar;
        bar.x = centreX - kBarWidth * 0.5;
        bar.y = barY;
        bar.width = kBarWidth;
        bar.height = kBarHeight;
        bar.plateX = bar.x - kBarPad;
        bar.plateY = barY - kBarPad;
        bar.plateWidth = kBarWidth + kBarPad * 2.0;
        bar.plateHeight = kBarHeight + kBarPad * 2.0;
        bar.plateRadius = kBarHeight * 0.5 + kBarPad;
        bar.plateColour = kBossTrack;
        bar.health = boss.healthBar.health;
        bar.lag = boss.healthBar.lag;
        healthBar(canvas, bar);

        // Over the bar, not above it: the name goes down after the plate so
        // its outline reads against the fill.
        TextStyle name;
        name.size = kNameSize;
        name.align = Align::Centre;
        name.baseline = Baseline::Alphabetic;
        text(canvas, content().mob(boss.typeIndex).name, centreX, barY + kNameDrop, name);

        // The tier under it, in the tier's own colour -- the same label and
        // the same colour the plate under the body carries. ALT swaps it for
        // the figures, which is where the health numbers live now.
        TextStyle tier;
        tier.size = kTierSize;
        tier.align = Align::Centre;
        tier.baseline = Baseline::Alphabetic;
        tier.fill = altHeld ? kPaper : rarityColor(boss.rarity);
        text(canvas,
             altHeld ? formatNumber(std::round(health), true) + "/" +
                           formatNumber(maxHealth, true)
                     : std::string(rarityLabel(boss.rarity)),
             centreX, barY + kBarHeight + kTierDrop, tier);

        // This flower's and its squad's share of the mob's health, on the
        // same line as the tier at the plate's left end: gold while the loot
        // rule would pay for it.
        if (const MobDamageShare* share = damageFresh ? damage.find(boss.netId) : nullptr) {
            char percent[16];
            std::snprintf(percent, sizeof percent, "%.1f%%", share->permille / 10.0);
            TextStyle dealt;
            dealt.size = kTierSize;
            dealt.align = Align::Left;
            dealt.baseline = Baseline::Alphabetic;
            dealt.fill = share->eligible ? kDamageShareGold : kPaper;
            text(canvas, percent, bar.plateX + bar.plateRadius * 0.5,
                 barY + kBarHeight + kTierDrop, dealt);
        }

        // The mob itself, no plate, centred on the bar's right end at 1.5x
        // the size a squadmate's avatar is drawn -- its picture's longer side as
        // wide as that flower -- with the squad HUD's pointer riding around it
        // aimed at the boss. All client-side: the bearing is from the flower
        // this client sees.
        const double iconX = bar.plateX + bar.plateWidth;
        const double iconY = barY + kBarHeight * 0.5;
        const Vec2 away = boss.position - eye;
        if (!boss.isInvisibleMobPart() && away.x * away.x + away.y * away.y > 1.0) {
            squadArrow(canvas, iconX, iconY, std::atan2(away.y, away.x), kIconScale);
        }
        const double commonRadius = content().mobStats(boss.typeIndex, Rarity::Common).radius;
        const double span = sprites_.mobPictureSpan(boss.typeIndex, commonRadius);
        const double box = kIconRadius * 2.0;
        // Opaque, unlike the rest of the layer: a mob is many overlapping
        // shapes, and each one see-through shows the parts under it.
        canvas.save();
        canvas.setGlobalAlpha(1.0f);
        sprites_.drawMobPicture(canvas, boss.typeIndex, boss.rarity, iconX, iconY, box,
                                2.0 * box / std::max(span, 1e-6), timeSeconds_, commonRadius);
        canvas.restore();
    }

    canvas.restore();
    // The last row's tier line, which is the lowest thing in the block.
    const double lastBarY = kTopMargin + static_cast<double>(bosses.size() - 1) * kRowSpacing;
    return lastBarY + kBarHeight + kTierDrop - descent(kTierSize);
}

void App::drawUniversalAnnouncement(Canvas& canvas, double clearOf) {
    const auto& cue = net_.view().universalCue();
    if (cue.sequence != universalAnnouncementSeen_) {
        universalAnnouncementSeen_ = cue.sequence;
        universalAnnouncementShownAt_ = timeSeconds_;
    }
    drawUniversalCue(canvas, cue.phase, timeSeconds_ - universalAnnouncementShownAt_, clearOf);
}

void App::drawAdminAnnouncement(Canvas& canvas, double clearOf) {
    const AdminAnnouncement& announcement = net_.adminAnnouncement();
    // Timed on this clock, from the frame a new one is first seen: the
    // sequence says WHICH one, and nothing about the network's clock has to
    // be compared with the app's.
    if (announcement.sequence != announcementSeen_) {
        announcementSeen_ = announcement.sequence;
        announcementShownAt_ = timeSeconds_;
    }
    if (announcement.text.empty()) return;
    const double age = timeSeconds_ - announcementShownAt_;
    if (age >= kAnnouncementSeconds) return;
    const double alpha =
        clamp(std::min(age / kAnnouncementFadeInSeconds,
                       (kAnnouncementSeconds - age) / kAnnouncementFadeOutSeconds),
              0.0, 1.0);

    // Credited to the account that made it, which the server signs the line
    // with -- not to a name written into the client.
    const std::string line =
        (announcement.author.empty() ? std::string("Announcement")
                                     : "Announcement from " + announcement.author) +
        ": " + announcement.text;
    const double width = measure(line, kAnnouncementTextSize) + kAnnouncementPad * 2.0;
    const double height = kAnnouncementTextSize + kAnnouncementPad * 2.0;
    const double top = std::max(kAnnouncementTop, clearOf > 0.0 ? clearOf + kAnnouncementGap : 0.0);
    const double centreX = canvas.width() * 0.5;

    canvas.save();
    canvas.setGlobalAlpha(static_cast<float>(alpha));
    canvas.beginPath();
    canvas.roundRect(static_cast<float>(centreX - width * 0.5), static_cast<float>(top),
                     static_cast<float>(width), static_cast<float>(height),
                     static_cast<float>(kAnnouncementRadius));
    setFill(canvas, kAnnouncementFill, kAnnouncementFillAlpha);
    canvas.fill();

    TextStyle style;
    style.size = kAnnouncementTextSize;
    style.align = Align::Centre;
    style.baseline = Baseline::Middle;
    text(canvas, line, centreX, top + height * 0.5, style);
    canvas.restore();
}

namespace {

/// The low-health vignette's shape, measured off death_ui_screenshot.png --
/// which was taken at zero health, so this is the vignette at full strength.
///
/// It is elliptical, fitted to the screen: `r` is 1 at the middle of every
/// edge and sqrt 2 in the corners, so a wide window darkens its sides no
/// further in than a tall one does. Nothing inside r = 0.8; from there black
/// rises 1.45 per unit of r, which is 0.29 at the edges' middles and 0.87 in
/// the corners -- what the screenshot's grass and walls both read.
constexpr double kVignetteInner = 0.8;
constexpr double kVignetteSlope = 1.45;
/// Health, as a fraction, below which the edges start to darken; the
/// vignette is at full strength at zero.
constexpr double kLowHealthStart = 0.5;
#ifdef __EMSCRIPTEN__
/// The browser's bitmap is baked at this fraction of the design size and
/// stretched: a falloff this gentle has nothing a bilinear stretch can lose.
constexpr int kVignetteBitmapDivisor = 4;
#endif

/// The falloff as one alpha byte per pixel of a `width` x `height` surface.
///
/// Per pixel rather than in rings: cpp_canvas has no gradient, and rings of
/// flat black leave a light hairline wherever two of them meet -- each one's
/// anti-aliased edge covers the shared pixel only partly, and two partial
/// coverages darken it less than either ring does. In the dark corners that
/// read as a set of contour lines.
void bakeVignette(std::vector<std::uint8_t>& mask, int width, int height) {
    mask.assign(static_cast<std::size_t>(width) * height, 0);
    const double cx = width * 0.5;
    const double cy = height * 0.5;
    for (int y = 0; y < height; ++y) {
        const double ny = (y + 0.5 - cy) / cy;
        for (int x = 0; x < width; ++x) {
            const double nx = (x + 0.5 - cx) / cx;
            const double r = std::sqrt(nx * nx + ny * ny);
            const double a = clamp(kVignetteSlope * (r - kVignetteInner), 0.0, 1.0);
            mask[static_cast<std::size_t>(y) * width + x] =
                static_cast<std::uint8_t>(std::lround(a * 255.0));
        }
    }
}

} // namespace

void App::prepareDarkness(Vec2 selfDrawn) {
    const Realm realm = net_.view().realm();
    if (realm != darkRealm_) {
        darkMap_.clear();
        darkRealm_ = realm;
    }
    const MapData* map = worldMaps_.forRealm(realm);
    darkFrame_ = map != nullptr && map->isDark();
    if (!darkFrame_) {
        if (!darkMap_.lights().empty()) darkMap_.clear();
        renderer_.setLightClip(nullptr);
        return;
    }
    darkFloor_ = darknessFloor(map->darkColor());
    // A scripted capture wants the lights where they come to rest, not
    // wherever the requested frame catches them easing in.
    const bool settle = config_.screenshotAfterFrames > 0;
    gatherLights(net_.view(), selfDrawn, &content(), lightSources_);
    darkMap_.step(lightSources_, easeStepSeconds(), settle);
    darkMap_.discs(timeSeconds_, lightDiscs_);
    renderer_.setLightClip(&lightDiscs_);
}

void App::drawDarkness(Canvas& canvas) {
    if (!darkFrame_) return;
    darkMap_.shade(canvas, renderer_.shakenCamera(camera_), lightDiscs_, darkFloor_);
}

double App::lowHealthTarget() const {
    // Dead is zero health, which is the screenshot's own full-strength state.
    // It is not the death card's: Close leaves it, since the flower is still
    // at zero.
    if (screen_ == Screen::Dead) return 1.0;
    if (screen_ != Screen::Playing || !net_.selfPlaced()) return 0.0;
    const SelfState& self = net_.view().self();
    // No max yet is no snapshot yet, not an empty bar.
    if (self.maxHealth <= 0) return 0.0;
    const double fraction = clamp(self.health / self.maxHealth, 0.0, 1.0);
    return clamp(1.0 - fraction / kLowHealthStart, 0.0, 1.0);
}

void App::drawLowHealthVignette(Canvas& canvas) {
    if (lowHealthVignette_ <= 0.01) return;
#ifdef __EMSCRIPTEN__
    // One bitmap, stretched over the frame by the browser -- a single GPU draw
    // a frame, and baked again only when the viewport changes shape.
    const int width = std::max(1, canvas.width() / kVignetteBitmapDivisor);
    const int height = std::max(1, canvas.height() / kVignetteBitmapDivisor);
    if (!vignetteBitmap_ || width != vignetteWidth_ || height != vignetteHeight_) {
        bakeVignette(vignetteMask_, width, height);
        std::vector<std::uint8_t> rgba(vignetteMask_.size() * 4, 0);
        for (std::size_t i = 0; i < vignetteMask_.size(); ++i) rgba[i * 4 + 3] = vignetteMask_[i];
        vignetteBitmap_ = std::make_unique<Canvas>(Canvas::createVirtual(width, height));
        vignetteBitmap_->putImageData(rgba, width, height, 0, 0);
        vignetteWidth_ = width;
        vignetteHeight_ = height;
    }
    canvas.setGlobalAlpha(static_cast<float>(lowHealthVignette_));
    canvas.drawCanvas(*vignetteBitmap_, 0, 0, static_cast<float>(canvas.width()),
                      static_cast<float>(canvas.height()));
    canvas.setGlobalAlpha(1.0f);
#else
    // Straight onto the device pixels, at their own resolution: a stretched
    // bitmap costs a filtered sample per pixel here, and darkenDevice is the
    // one-to-one integer path built for exactly this -- about what the death
    // wash's flat fillRect costs.
    const int width = canvas.pixelWidth();
    const int height = canvas.pixelHeight();
    if (width != vignetteWidth_ || height != vignetteHeight_) {
        bakeVignette(vignetteMask_, width, height);
        vignetteWidth_ = width;
        vignetteHeight_ = height;
    }
    canvas.setGlobalAlpha(static_cast<float>(lowHealthVignette_));
    canvas.darkenDevice(vignetteMask_.data(), width, height, 0, 0);
    canvas.setGlobalAlpha(1.0f);
#endif
}

} // namespace flix
