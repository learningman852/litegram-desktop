// LiteGram: settings page for AI ad detection.
#pragma once

#include "settings/settings_common.h"
#include "settings/settings_common_session.h"

namespace Window {
class SessionController;
} // namespace Window

namespace Settings {

class ExtrasAiAds : public Section<ExtrasAiAds> {
public:
	ExtrasAiAds(QWidget *parent, not_null<Window::SessionController*> controller);

	[[nodiscard]] rpl::producer<QString> title() override;

private:
	void setupContent();
};

[[nodiscard]] Type ExtrasAiAdsId();

} // namespace Settings
