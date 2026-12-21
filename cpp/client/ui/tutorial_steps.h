#pragma once

#include <iterator>

namespace flix::ui {

enum class TutorialGesture { None, Movement, ExtendPetals, OpenInventory, EquipPetal, OpenCrafting };

struct TutorialStep {
    const char* title;
    const char* description;
    bool skipButton;
    TutorialGesture gesture = TutorialGesture::None;
    bool highlightCrafting = false;
};

// Cards appear in this order. A gesture takes the place of the Next button.
// Use <br> for a line break and <em> for a quieter aside.
inline constexpr TutorialStep kTutorialSteps[] = {
    {"Welcome to flowrix.sussybite.dev!",
     "Let's learn the basics! You'll learn how to move, use petals, equip items, and craft "
     "upgrades.",
     true, TutorialGesture::None},
    {"Movement",
     "Use <strong>W/A/S/D</strong> or <strong>Arrow Keys</strong> to move your flower around the "
     "world. Try moving now!",
     true, TutorialGesture::Movement},
    {"Extending Petals",
     "Hold <strong>SPACE</strong> to extend your petals outward for maximum reach and damage. Try "
     "it now!<br><br>Your petals protect you and damage enemies that touch them.",
     true, TutorialGesture::ExtendPetals},
    {"Loadout Bar",
     "This is your <strong>Loadout Bar</strong> at the bottom of the screen. Here you can equip "
     "petals and items to use in battle.<br><br>Each slot can be accessed using keys "
     "<strong>1-9 and 0</strong>.",
     false, TutorialGesture::None},
    {"Inventory",
     "Press <strong>Z</strong> to open your inventory. This is where all your collected petals and "
     "items are stored.<br><br>You can <strong>drag and drop</strong> items from your inventory to "
     "your loadout bar to equip them.",
     true, TutorialGesture::OpenInventory},
    {"Equipping Petals",
     "Try dragging a petal from your inventory to any slot in the loadout bar!<br><br><em>Tip: "
     "Different petals have different abilities. Experiment to find your favorite "
     "combination!</em>",
     true, TutorialGesture::EquipPetal},
    {"Crafting",
     "Press <strong>C</strong> to open the crafting menu. Crafting allows you to combine 5 items "
     "of the same type and rarity to create 1 item of higher rarity!",
     true, TutorialGesture::OpenCrafting},
    {"How to Craft",
     "To craft:<br>1. Click on an item in the crafting menu (that you have at least 5 of) to add 5 "
     "to the crafting circle<br>2. Click the <strong>Craft</strong> button<br>3. If successful, "
     "you'll get a higher rarity item!<br><br><em>Note: Success chance decreases with higher "
     "rarities. You can close this menu with C.</em>",
     false, TutorialGesture::None, true},
    {"Combat Tips",
     "Your petals automatically damage enemies that touch them. More petals = more "
     "protection!<br><br>\xE2\x80\xA2 <strong>Health</strong>: Each petal has health and will break "
     "when damaged<br>\xE2\x80\xA2 <strong>Damage</strong>: Higher rarity petals deal more "
     "damage<br>\xE2\x80\xA2 <strong>Strategy</strong>: Mix defensive and offensive petals for best "
     "results",
     false, TutorialGesture::None},
    {"Additional Controls",
     "<strong>K</strong> - Toggle mouse/keyboard controls<br><strong>H</strong> - Toggle "
     "hitboxes<br><strong>+/-</strong> - Zoom in/out<br><strong>Enter</strong> - Open "
     "chat<br><strong>ESC</strong> - Open settings<br><br>You can customize controls in the "
     "Settings menu!",
     false, TutorialGesture::None},
    {"Tutorial Complete!",
     "You're ready to explore! Defeat enemies, collect petals, craft upgrades, and become the "
     "strongest flower in the garden!<br><br>Good luck!",
     false, TutorialGesture::None},
};

inline constexpr int kTutorialStepCount = std::size(kTutorialSteps);

} // namespace flix::ui
