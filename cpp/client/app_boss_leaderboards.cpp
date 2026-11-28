#include "client/app.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <utility>

#include "client/minimap.h"
#include "client/ui/draw.h"
#include "shared/game/constants.h"
#include "shared/game/difficulty.h"
#include "shared/game/terrain.h"

namespace flix
{
    using namespace flix::ui;
    
    std::string arenaScoreLabel(double score)
    {
        char buffer[32];
        if (score >= 1e6)
        {
            std::snprintf(buffer, sizeof buffer, score >= 1e7 ? "%.0fM" : "%.1fM", score / 1e6);
            return buffer;
        }
        if (score >= 1e3)
        {
            std::snprintf(buffer, sizeof buffer, score >= 1e4 ? "%.0fk" : "%.1fk", score / 1e3);
            return buffer;
        }
        return std::to_string(static_cast<long long>(std::floor(score)));
    }
    void App::drawArenaLeaderboard(Canvas &canvas)
    {
        // Every flower in the ring, best score first. Only arena players are ever
        // streamed to an arena client, so the entity table IS the roster.
        struct Row
        {
            std::string name;
            double score = 0;
        };
        std::vector<Row> rows;
        for (const auto &entry : net_.view().entities())
        {
            const RemoteEntity &entity = entry.second;
            if (entity.kind != net::EntityKind::Player)
                continue;
            rows.push_back({entity.name.empty() ? std::string("Unnamed") : entity.name,
                            static_cast<double>(entity.arenaScore)});
        }
        if (rows.empty())
            return;
        std::stable_sort(rows.begin(), rows.end(),
                         [](const Row &a, const Row &b)
                         { return a.score > b.score; });
        const std::size_t shown = std::min<std::size_t>(rows.size(), 10);
        const double maxScore = std::max(1.0, rows.front().score);

        // gardn's proportions, as the browser build lays them out: a green pill
        // header with the flower count, a dark container, and a dark pill per row
        // with a flower-coloured progress bar behind centred "Name - Score".
        constexpr double kRowW = 200.0;
        constexpr double kRowH = 20.0;
        constexpr double kRowGap = 4.0;
        constexpr double kHeaderH = 36.0;
        constexpr double kHeaderPadX = 14.0;
        constexpr double kPanelPad = 10.0;
        constexpr double kBorder = 5.0;
        constexpr double kRadius = 7.0;

        const double headerW = kRowW + kHeaderPadX * 2.0;
        const double panelW = headerW + kPanelPad * 2.0;
        const double rowsH = shown * kRowH + (shown > 0 ? shown - 1 : 0) * kRowGap;
        const double panelH = kHeaderH + kPanelPad * 2.0 + rowsH + kPanelPad;
        const double x = canvas.width() - panelW - 20.0;
        const double y = 20.0;

        canvas.save();
        canvas.setLineJoin("round");

        setFill(canvas, 0x555555u);
        setStroke(canvas, 0x454545u);
        canvas.setLineWidth(static_cast<float>(kBorder));
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(panelW),
                         static_cast<float>(panelH), static_cast<float>(kRadius));
        canvas.stroke();
        canvas.fill();

        const double headerX = x + (panelW - headerW) * 0.5;
        const double headerY = y + kPanelPad;
        setFill(canvas, 0x55BB55u);
        setStroke(canvas, 0x469646u);
        canvas.setLineWidth(static_cast<float>(kBorder));
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(headerX), static_cast<float>(headerY),
                         static_cast<float>(headerW), static_cast<float>(kHeaderH),
                         static_cast<float>(kRadius));
        canvas.stroke();
        canvas.fill();

        TextStyle header;
        header.size = 18.0;
        header.fill = 0xFFFFFFu;
        header.stroke = 0x222222u;
        header.align = Align::Centre;
        header.baseline = Baseline::Middle;
        text(canvas, rows.size() == 1 ? std::string("1 Flower") : std::to_string(rows.size()) + " Flowers",
             headerX + headerW * 0.5, headerY + kHeaderH * 0.5, header);

        const double rowsX = x + (panelW - kRowW) * 0.5;
        const double rowsY = headerY + kHeaderH + kPanelPad;
        const double rowFont = kRowH * 0.75;
        TextStyle rowStyle;
        rowStyle.size = rowFont;
        rowStyle.fill = 0xFFFFFFu;
        rowStyle.stroke = 0x222222u;
        rowStyle.align = Align::Centre;
        rowStyle.baseline = Baseline::Middle;

        canvas.setLineCap("round");
        for (std::size_t i = 0; i < shown; ++i)
        {
            const Row &row = rows[i];
            const double rowY = rowsY + i * (kRowH + kRowGap);
            const double cy = rowY + kRowH * 0.5;
            const double ratio = clamp(row.score / maxScore, 0.0, 1.0);
            const double inset = kRowH * 0.5;

            // The dark track, as a thick rounded line.
            setStroke(canvas, 0x222222u);
            canvas.setLineWidth(static_cast<float>(kRowH));
            canvas.beginPath();
            canvas.moveTo(static_cast<float>(rowsX + inset), static_cast<float>(cy));
            canvas.lineTo(static_cast<float>(rowsX + kRowW - inset), static_cast<float>(cy));
            canvas.stroke();

            // The flower-coloured fill, a little narrower so the track shows.
            if (ratio > 0.0)
            {
                setStroke(canvas, 0xFFE763u);
                canvas.setLineWidth(static_cast<float>(kRowH * 0.8));
                const double segment = (kRowW - kRowH) * ratio;
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(rowsX + inset), static_cast<float>(cy));
                canvas.lineTo(static_cast<float>(rowsX + inset + segment), static_cast<float>(cy));
                canvas.stroke();
            }

            text(canvas, row.name + " - " + arenaScoreLabel(row.score), rowsX + kRowW * 0.5, cy,
                 rowStyle);
        }
        canvas.restore();
    }

    void App::drawMobDamageBoard(Canvas &canvas, double timeSeconds)
    {
        const MobDamageBoardState &board = net_.mobDamageBoard();
        if (!board.active || board.rows.empty())
            return;
        // The server resends every quarter second while the fight is on; silence
        // means it ended (the mob died, or this flower did), or the line lagged.
        const double sinceMillis = renderClockMillis() - board.receivedAtMillis;
        if (sinceMillis > 1500.0)
            return;
        // The arena puts its own scoreboard in this corner, and a map that hides
        // its minimap has no corner to hang this under.
        const Realm realm = net_.view().realm();
        if (isTrialRealm(realm) || realm == Realm::Arena)
            return;
        if (const MapData *map = worldMaps_.forRealm(realm))
        {
            if (!map->showsMinimap())
                return;
        }

        constexpr double kPanelW = kMinimapSize;
        constexpr double kPad = 10.0;
        constexpr double kBorder = 4.0;
        constexpr double kRadius = 7.0;
        constexpr double kTitleH = 22.0;
        constexpr double kPictureBox = 56.0;
        constexpr double kRowH = 18.0;
        constexpr double kRowGap = 3.0;
        constexpr double kFooterH = 18.0;
        // The bar colours. Only the viewer's own side matters: gold when the
        // viewer (alone or with their squad) is being paid, silver for the
        // viewer's own row when not, and silver for everyone outside the squad.
        constexpr std::uint32_t kSilver = 0xC0C0C0u;
        constexpr std::uint32_t kGold = 0xFFD700u;

        const std::size_t shown = board.rows.size();
        // A gap before the player's own row when it is not in the top ten, so
        // "37." does not read as the eleventh.
        const bool detached = shown > 0 && board.rows.back().self && board.rows.back().rank > 10;
        const double gap = detached ? 6.0 : 0.0;
        const double panelH = kPad + kTitleH + 4.0 + kPictureBox + 6.0 + shown * kRowH +
                              (shown - 1) * kRowGap + gap + 6.0 + kFooterH + kPad * 0.5;
        const double x = canvas.width() - kMinimapSize - kMinimapPadding;
        // Under the minimap and the realm caption it carries.
        const double y = kMinimapPadding + kMinimapSize + 34.0;

        canvas.save();
        canvas.setLineJoin("round");
        setFill(canvas, 0x555555u);
        setStroke(canvas, 0x454545u);
        canvas.setLineWidth(static_cast<float>(kBorder));
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(x), static_cast<float>(y), static_cast<float>(kPanelW),
                         static_cast<float>(panelH), static_cast<float>(kRadius));
        canvas.stroke();
        canvas.fill();

        // The mob's name.
        TextStyle title;
        title.size = 16.0;
        title.fill = 0xFFFFFFu;
        title.stroke = 0x222222u;
        title.align = Align::Centre;
        title.baseline = Baseline::Middle;
        text(canvas, content().mob(board.mobIndex).name, x + kPanelW * 0.5, y + kPad + kTitleH * 0.5,
             title);

        // Its picture, on a plate in its rarity's colour.
        const double plateX = x + (kPanelW - kPictureBox) * 0.5;
        const double plateY = y + kPad + kTitleH + 4.0;
        setFill(canvas, rarityColor(board.rarity));
        setStroke(canvas, shade(rarityColor(board.rarity), 0.8));
        canvas.setLineWidth(3.0f);
        canvas.beginPath();
        canvas.roundRect(static_cast<float>(plateX), static_cast<float>(plateY),
                         static_cast<float>(kPictureBox), static_cast<float>(kPictureBox), 5.0f);
        canvas.fill();
        canvas.stroke();
        const double radius = content().mobStats(board.mobIndex, Rarity::Common).radius;
        sprites_.drawMobPicture(canvas, board.mobIndex, board.rarity, plateX + kPictureBox * 0.5,
                                plateY + kPictureBox * 0.5, kPictureBox * 0.85, kPictureBox * 0.7,
                                timeSeconds, radius);

        // One row per player: a dark track, a bar as long as their share of the
        // MOB'S health, and "rank. name - percent" over it.
        TextStyle rowStyle;
        rowStyle.size = kRowH * 0.7;
        rowStyle.fill = 0xFFFFFFu;
        rowStyle.stroke = 0x222222u;
        rowStyle.align = Align::Centre;
        rowStyle.baseline = Baseline::Middle;
        const double rowsX = x + kPad;
        const double rowsW = kPanelW - kPad * 2.0;
        const double rowsY = plateY + kPictureBox + 6.0;
        const double inset = kRowH * 0.5;
        canvas.setLineCap("round");
        for (std::size_t i = 0; i < shown; ++i)
        {
            const MobBoardRow &row = board.rows[i];
            const bool lastDetached = detached && i + 1 == shown;
            const double cy = rowsY + i * (kRowH + kRowGap) + (lastDetached ? gap : 0.0) + kRowH * 0.5;
            const double ratio = clamp(row.permille / 1000.0, 0.0, 1.0);

            // The player's own row is ringed in white so it can be found.
            if (row.self)
            {
                setStroke(canvas, 0xFFFFFFu);
                canvas.setLineWidth(static_cast<float>(kRowH + 4.0));
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(rowsX + inset), static_cast<float>(cy));
                canvas.lineTo(static_cast<float>(rowsX + rowsW - inset), static_cast<float>(cy));
                canvas.stroke();
            }
            setStroke(canvas, 0x222222u);
            canvas.setLineWidth(static_cast<float>(kRowH));
            canvas.beginPath();
            canvas.moveTo(static_cast<float>(rowsX + inset), static_cast<float>(cy));
            canvas.lineTo(static_cast<float>(rowsX + rowsW - inset), static_cast<float>(cy));
            canvas.stroke();

            if (ratio > 0.0)
            {
                setStroke(canvas, row.eligible && (row.self || row.squad) ? kGold : kSilver);
                canvas.setLineWidth(static_cast<float>(kRowH * 0.8));
                const double segment = (rowsW - kRowH) * ratio;
                canvas.beginPath();
                canvas.moveTo(static_cast<float>(rowsX + inset), static_cast<float>(cy));
                canvas.lineTo(static_cast<float>(rowsX + inset + segment), static_cast<float>(cy));
                canvas.stroke();
            }

            std::string name = row.name.empty() ? std::string("Unnamed") : row.name;
            if (name.size() > 10)
                name = name.substr(0, 9) + "...";
            char percent[16];
            std::snprintf(percent, sizeof percent, "%.1f%%", row.permille / 10.0);
            text(canvas, std::to_string(row.rank) + ". " + name + " - " + percent,
                 rowsX + rowsW * 0.5, cy, rowStyle);
        }

        // How long ago the mob appeared, when the server knew.
        if (board.ageMillis >= 0.0)
        {
            const double seconds = (board.ageMillis + sinceMillis) / 1000.0;
            char age[48];
            if (seconds >= 60.0)
            {
                std::snprintf(age, sizeof age, "spawned %dm %.1fs ago",
                              static_cast<int>(seconds / 60.0), std::fmod(seconds, 60.0));
            }
            else
            {
                std::snprintf(age, sizeof age, "spawned %.1fs ago", seconds);
            }
            TextStyle footer;
            footer.size = 13.0;
            footer.fill = 0xFFFFFFu;
            footer.stroke = 0x222222u;
            footer.align = Align::Centre;
            footer.baseline = Baseline::Middle;
            text(canvas, age, x + kPanelW * 0.5, y + panelH - kPad * 0.5 - kFooterH * 0.5, footer);
        }
        canvas.restore();
    }
}