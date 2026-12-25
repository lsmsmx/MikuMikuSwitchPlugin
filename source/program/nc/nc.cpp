#include "Config.hpp"
#include "nc.hpp"
#include "diva_nc.hpp"
#include "game/game.hpp"
#include "input.hpp"
#include "db.hpp"
#include "game/dsc.hpp"
#include "game/target.hpp"
#include "mod.hpp"
#include "save_data.hpp"

#include "ui/pv_sel.hpp"
#include "ui/result.hpp"
#include "ui/customize_sel.hpp"


namespace nc {
    void init() {

        // Install the pvsel/result hooks unconditionally: they branch on
        // Config::enableFtUi themselves (PS4 vs Switch), and song search / jump
        // must keep working even when New Classics is off. NC-only behaviour is
        // gated inside the hooks, not by skipping their install.
        pvsel::init();
        results::init();

        game::init();
        input::init();
        db::init();
        dsc::init();
        target::init();

        mod_nc::init();

    }
}
