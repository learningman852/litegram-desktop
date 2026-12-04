// LiteGram: AI ad detection, ported from the Python LiteGram (app/core.py ai_*).
#pragma once

#include "rpl/producer.h"

#include <optional>

class HistoryItem;
class PeerData;

namespace Ui {
class PopupMenu;
} // namespace Ui

namespace AiAds {

enum class Provider {
	Jev,
	OpenAI,
};

struct Config {
	bool enabled = false;
	Provider provider = Provider::Jev;
	QString baseUrl;
	QString apiKey;
	QString model;
	QString action; // "hide" or "collapse" (LiteGram: folded like filter rules)
	double threshold = 0.7;
};

[[nodiscard]] QString DefaultBaseUrl(Provider provider);
[[nodiscard]] QString DefaultModel(Provider provider);

// Settings live in ExtrasSettings JSON under "aiAds".
[[nodiscard]] Config config();
void setConfig(const Config &value);
[[nodiscard]] rpl::producer<> configChanges();
[[nodiscard]] bool enabled();

// LiteGram: hook used by FiltersController::filtered().
// May be called from any thread; only reads the verdict cache.
[[nodiscard]] bool isHiddenAd(not_null<HistoryItem*> item);
[[nodiscard]] bool hasHiddenAds(not_null<PeerData*> peer);
// LiteGram: true when aiAds.action is "collapse" (fold instead of hide).
[[nodiscard]] bool collapseAds();

// LiteGram: called when a message view is created (main thread).
void noteViewed(not_null<HistoryItem*> item);

// Manual marks always beat the model and are sent as few-shot examples.
void mark(not_null<HistoryItem*> item, bool isAd);
[[nodiscard]] std::optional<bool> effectiveVerdict(not_null<HistoryItem*> item);
void addContextMenuActions(not_null<Ui::PopupMenu*> menu, HistoryItem *item);

void clearCache();
void clearMarks();
[[nodiscard]] int cachedCount();
[[nodiscard]] int marksCount();

// Sends two sample messages; done(error) with empty error on success.
void testConnection(Fn<void(QString)> done);

} // namespace AiAds
