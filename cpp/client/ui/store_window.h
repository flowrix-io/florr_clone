#pragma once
// Shared layout and drawing for the green store windows. Each panel owns
// its actions, currency, network replies and input.
#include <functional>
#include <string>
#include <vector>

#include "client/ui/menu_style.h"

namespace flix::ui::store {

inline constexpr double kWindowWidth = 746.0;
inline constexpr double kWindowHeight = 541.4;
inline constexpr double kWindowPad = 13.0;
inline constexpr auto kWindowFill = kStoreWindowSkin.fill;
inline constexpr auto kWindowRim = kStoreWindowSkin.border;
inline constexpr double kLineHeight = 1.4;
inline constexpr double kCloseSide = 25.0;
inline constexpr double kStripTop = 10.0 + kMenuTitleSize * kLineHeight + 10.0;
inline constexpr double kStripHeight = 50.0;
inline constexpr double kTabWidth = 100.0;
inline constexpr double kTabHeight = 30.0;
inline constexpr double kTabSize = 16.0;
inline constexpr double kButtonBorder = 4.0;
inline constexpr double kButtonRadius = 4.0;
inline constexpr double kHeaderTop = kStripTop + kStripHeight + 8.0;
inline constexpr double kOffersHeadingSize = 20.0;
inline constexpr double kSubSize = 14.0;
inline constexpr double kHeadingMiddle = kHeaderTop + kOffersHeadingSize * kLineHeight * 0.5;
inline constexpr double kSubMiddle =
    kHeaderTop + (kOffersHeadingSize + kSubSize * 0.5) * kLineHeight;
inline constexpr double kHeaderHeight = (kOffersHeadingSize + kSubSize) * kLineHeight;
inline constexpr double kGridTop = kHeaderTop + kHeaderHeight + 10.0;
inline constexpr double kPlateRadius = 5.0;
inline constexpr double kTile = 80.0;
inline constexpr double kDialogPad = 20.0;
inline constexpr double kDialogGap = 20.0;
inline constexpr double kDialogTitleSize = 24.0;
inline constexpr double kDialogLineSize = 14.0;
inline constexpr double kDialogButtonHeight = 28.0;
inline constexpr double kDialogButtonGap = 10.0;
inline constexpr double kDialogCancelExtra = 28.0;
inline constexpr double kDialogCancelSize = 16.0;
inline constexpr auto kDialogGrey = kControlMid;

TextStyle windowText(double size, Align align = Align::Centre, std::uint32_t fill = kPaper);
double textPad(double size);
Rect drawHeader(Canvas&, Rect panel, const char* title, Vec2 mouse, Vec2 press, bool held);
/// Returns the square reserved for the panel's currency icon.
Rect drawBalance(Canvas&, Rect panel, const std::string& balance, const char* line1, const char* line2);
std::vector<std::string> wrapMessage(const std::string& body, double size, double maxWidth);

struct Dialog {
    double scrim = 0;
    double stage = 0;
    double grow = 0;

    /// Returns true until the closing animation has finished.
    bool advance(bool open, double dt);
    void dim(Canvas&, Rect panel) const;

    /// Returns the dismiss button. Confirmations supply the tile and action
    /// button painter, while alerts have only a message and OK.
    using DrawAction = std::function<void(Rect tile, Rect action)>;
    Rect drawMessage(Canvas&, Rect panel, const std::vector<std::string>& lines, Vec2 mouse,
                     Vec2 press, bool held, const DrawAction& action = {}) const;
};

} // namespace flix::ui::store
