// Windowed macOS host for the same translated code, for testing without a phone.

#include <rex/app/title_app.h>

#include "generated/default/hphbp_init.h"
#include "renderer_options.h"

void StartInputScript();  // input_script.cpp

class HphbpApp : public rex::app::TitleApp {
 public:
  HphbpApp() : TitleApp("hphbp", kPPCImageConfig) {
    // HPHBP_BACKGROUND_SHADERS=1 or 0 stands for the switch in the iOS app's settings.
    const char* background = std::getenv("HPHBP_BACKGROUND_SHADERS");
    hphbp::ConfigureShaders(background ? *background == '1' : hphbp::kBackgroundByDefault);
  }

 protected:
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    StartInputScript();
    return TitleApp::OnTitleLaunch(title);
  }
};

REX_TITLE_APP(HphbpApp)
