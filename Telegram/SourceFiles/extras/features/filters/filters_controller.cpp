
#include "extras/features/filters/filters_controller.h"

#include "extras/extras_settings.h"
#include "extras/features/ai_ads/ai_ads.h"
#include "extras/features/filters/filters_cache_controller.h"
#include "extras/features/filters/filters_utils.h"
#include "extras/utils/telegram_helpers.h"
#include "data/data_groups.h"
#include "data/data_peer.h"
#include "data/data_peer_id.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "unicode/regex.h"

#include <memory>
#include <set>
#include <unordered_set>

namespace FiltersController {

std::unordered_set<long long> showingFilteredMessages;

bool filterBlocked(const not_null<HistoryItem*> item) {
	if (item->from() != item->history()->peer) {
		if (isBlocked(item)) {
			return true;
		}
	}
	if (const auto forwarded = item->Get<HistoryMessageForwarded>()) {
		if (const auto originalSender = forwarded->originalSender) {
			if (isBlocked(not_null{ originalSender })) {
				return true;
			}
		}
	}
	if (const auto bot = item->viaBot()) {
		if (isBlocked(not_null{ bot })) {
			return true;
		}
	}
	return false;
}

std::optional<FilterVerdict> isFiltered(
		const QString &str,
		long long dialogId,
		const std::shared_ptr<const FiltersCacheController::Cache> &cache) {
	if (str.isEmpty()) {
		return std::nullopt;
	}

	const auto icuStr = icu::UnicodeString(reinterpret_cast<const UChar*>(str.constData()), str.length());

	const auto matches = [&](const ReversiblePattern &pattern)
	{
		UErrorCode status = U_ZERO_ERROR;

		const auto matcher = std::unique_ptr<icu::RegexMatcher>(pattern.pattern->matcher(icuStr, status));
		if (U_FAILURE(status) || !matcher) {
			LOG(("FILTER FAILED: %1").arg(u_errorName(status)));
			return false;
		}

		const auto match = matcher->find();
		const auto reversed = pattern.reversed;

		if ((!reversed && match) || (reversed && !match)) {
			return true;
		}
		return false;
	};

	// LiteGram: a "hide" rule wins over a "collapse" rule; the first
	// matching collapse rule names the placeholder.
	auto result = FilterVerdict();
	const auto apply = [&](const ReversiblePattern &pattern) {
		if (!matches(pattern)) {
			return false;
		}
		if (!pattern.collapse) {
			result = FilterVerdict{ .filtered = true };
			return true; // final
		}
		if (!result.filtered) {
			result = FilterVerdict{
				.filtered = true,
				.collapse = true,
				.label = pattern.label,
			};
		}
		return false;
	};

	if (const auto i = cache->patternsByDialogId.find(dialogId); i != cache->patternsByDialogId.end()) {
		for (const auto &pattern : i->second) {
			if (apply(pattern)) {
				return result;
			}
		}
	}

	const auto exclusions = cache->exclusionsByDialogId.find(dialogId);
	if (!cache->sharedPatterns.empty()) {
		for (const auto &pattern : cache->sharedPatterns) {
			if (exclusions != cache->exclusionsByDialogId.end() && exclusions->second.contains(pattern)) {
				continue;
			}
			if (apply(pattern.pattern)) {
				return result;
			}
		}
	}
	return result;
}

bool isEnabled(not_null<PeerData*>) {
	const auto &settings = ExtrasSettings::getInstance();
	// LiteGram: shared rules always cover groups as well as channels;
	// the separate "in chats" switch is no longer consulted.
	return settings.filtersEnabled();
}

bool isBlocked(const not_null<HistoryItem*> item) {
	const auto &settings = ExtrasSettings::getInstance();

	auto shadowBanMatched = false;
	const auto blocked = [&]() -> bool
	{
		const auto isShadowBanned = [&](PeerData *peer) {
			return peer
				&& (peer->isUser() || peer->isBroadcast())
				&& settings.isShadowBanned(getDialogIdFromPeer(peer));
		};

		if (isShadowBanned(item->from())
			&& item->from()->id != item->history()->peer->id) {
			shadowBanMatched = true;
			return true;
		}

		if (item->from()->isUser()
			&& item->from()->asUser()->isBlocked()) {
			// don't hide messages if it's a dialog with blocked user
			return item->from()->asUser()->id != item->history()->peer->id;
		}

		const auto forwarded = item->Get<HistoryMessageForwarded>();
		const auto originalSender = forwarded ? forwarded->originalSender : nullptr;
		if (!originalSender) {
			return false;
		}
		const auto originalShadowBanned = isShadowBanned(originalSender);
		const auto originalBlocked = originalSender->isUser()
			&& originalSender->asUser()->isBlocked();
		if (!originalShadowBanned && !originalBlocked) {
			return false;
		}
		shadowBanMatched = originalShadowBanned;
		return true;
	}();

	return settings.filtersEnabled()
		&& (shadowBanMatched || settings.hideFromBlocked())
		&& blocked;
}

bool isBlocked(const not_null<PeerData*> peer) {
	const auto &settings = ExtrasSettings::getInstance();
	return settings.filtersEnabled() &&
	(
		(peer->isUser() && peer->asUser()->isBlocked() && settings.hideFromBlocked()) ||
		((peer->isUser() || peer->isBroadcast()) && settings.isShadowBanned(getDialogIdFromPeer(peer)))
	);
}

// LiteGram: messages the user clicked open, keyed by (peer, msg id).
std::set<std::pair<uint64, int64>> expandedCollapsed;

[[nodiscard]] bool isExpanded(not_null<HistoryItem*> item) {
	return !expandedCollapsed.empty()
		&& expandedCollapsed.contains(
			{ item->history()->peer->id.value, item->id.bare });
}

// LiteGram: shared by filtered() and collapsedText().
std::optional<FilterVerdict> verdict(const not_null<HistoryItem*> item) {
	if (showingFilteredMessages.contains(item->history()->peer->id.value)) {
		return std::nullopt;
	}

	// LiteGram: AI-detected / manually marked ads hide like a filter match,
	// independent of the regex filters switch.
	if (AiAds::isHiddenAd(item)) {
		// LiteGram: aiAds.action == "collapse" uses the same placeholder.
		if (AiAds::collapseAds()) {
			return FilterVerdict{
				.filtered = true,
				.collapse = true,
				.label = u"AI \u5E7F\u544A"_q,
			};
		}
		return FilterVerdict{ .filtered = true };
	}

	const auto &settings = ExtrasSettings::getInstance();
	if (!settings.filtersEnabled()) {
		return std::nullopt;
	}

	if (item->out()) {
		return std::nullopt;
	}

	if (filterBlocked(item)) {
		FiltersCacheController::putHiddenBlockedMessage(item);
		return FilterVerdict{ .filtered = true };
	}

	if (!isEnabled(item->history()->peer)) return std::nullopt;

	const auto cached = FiltersCacheController::isFiltered(item);
	if (cached.has_value()) {
		return cached;
	}
	const auto group = item->history()->owner().groups().find(item);
	const auto cache = FiltersCacheController::snapshot();
	const auto res = isFiltered(
		FilterUtils::extractAllText(item, group),
		getDialogIdFromPeer(item->history()->peer),
		cache);

	// sometimes item has empty text.
	// so we cache result only if
	// processed item is filterable
	if (res.has_value()) {
		FiltersCacheController::putFiltered(item, group, *res, cache);
		return res;
	}
	return std::nullopt;
}

bool filtered(const not_null<HistoryItem*> item) {
	const auto result = verdict(item);
	if (!result || !result->filtered) {
		return false;
	}
	// LiteGram: an opened collapsed message is shown normally.
	return !(result->collapse && isExpanded(item));
}

std::optional<QString> collapsedText(not_null<HistoryItem*> item) {
	if (item->isService()) {
		// Service messages have no placeholder: collapse acts as hide.
		return std::nullopt;
	}
	const auto result = verdict(item);
	if (!result || !result->filtered || !result->collapse || isExpanded(item)) {
		return std::nullopt;
	}
	auto label = result->label.simplified();
	if (label.size() > 24) {
		label = label.left(23) + QChar(0x2026);
	}
	const auto group = item->history()->owner().groups().find(item);
	const auto count = group ? int(group->items.size()) : 1;
	// "已折叠 N 条消息（命中：xxx）"
	return u"\u5DF2\u6298\u53E0 "_q
		+ QString::number(count)
		+ u" \u6761\u6D88\u606F\uFF08\u547D\u4E2D\uFF1A"_q
		+ label
		+ u"\uFF09"_q;
}

void expandCollapsed(not_null<HistoryItem*> item) {
	const auto peerId = item->history()->peer->id.value;
	expandedCollapsed.insert({ peerId, item->id.bare });
	if (const auto group = item->history()->owner().groups().find(item)) {
		for (const auto &groupItem : group->items) {
			expandedCollapsed.insert({ peerId, groupItem->id.bare });
		}
	}
	FiltersCacheController::fireUpdate();
}

std::optional<bool> filteredMessagesShown(not_null<PeerData*> peer) {
	if (!showingFilteredMessages.contains(peer->id.value)
		&& !FiltersCacheController::hasFilteredMessages(peer)
		&& !AiAds::hasHiddenAds(peer)) { // LiteGram
		return std::nullopt;
	}
	return showingFilteredMessages.contains(peer->id.value);
}

void toggleFilteredMessagesShown(not_null<PeerData*> peer) {
	if (showingFilteredMessages.contains(peer->id.value)) {
		showingFilteredMessages.erase(peer->id.value);
	} else {
		showingFilteredMessages.insert(peer->id.value);
	}
	FiltersCacheController::fireUpdate();
}

void invalidate(not_null<HistoryItem*> item) {
	const auto &settings = ExtrasSettings::getInstance();
	if (!settings.filtersEnabled()) {
		return;
	}

	FiltersCacheController::invalidate(item);
}

}
