#include "ft_ui.hpp"
#include "Config.hpp"
#include "logger.hpp"
#include "diva_ftui.hpp"
#include "menus/menus.hpp"
#include "mod_ft.hpp"

namespace ft_ui {

    void init() {

        if (!Config::enableFtUi) {
            // Keep the "a dialog is on screen" detection alive even without the FT
            // build, so the PVsel overlays hide under the game's own help window.
            genericDialog::InstallDetectionOnly();
            return;
        }

        diva_ftui::init();

        pvSel::init();
        result::init();
        pause_menu::init();
        pvWatch::init();

        genericDialog::init();
        customize::init();

        mod_core::init();
        mod_core::preInit();

    }

} // namespace ft_ui
