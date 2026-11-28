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
}
