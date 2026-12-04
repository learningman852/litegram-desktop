#include "extras/features/filters/filters_cache_controller.h"

#include "extras/data/extras_database.h"
#include "extras/features/filters/filters_controller.h"
#include "data/data_groups.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "rpl/event_stream.h"

#include <memory>
#include <mutex>
#include <unordered_set>

namespace FiltersCacheController {

std::mutex rebuildMutex;
std::mutex cacheMutex;
std::mutex filteredMessagesMutex;

rpl::event_stream<> filtersUpdateStream;

void fireUpdate() {
	filtersUpdateStream.fire({});
}

rpl::producer<> updates() {
	return filtersUpdateStream.events();
}

std::shared_ptr<const Cache> cache;

std::unordered_map<
	long long,
	std::unordered_map<int64, FiltersController::FilterVerdict>> filteredMessages;
std::unordered_set<BareId> dialogsWithHiddenBlockedMessages; // purely for show / hide filtered messages

// LiteGram: quote every ASCII punctuation character for ICU.
QString EscapeLiteral(const QString &text) {
	auto result = QString();
	result.reserve(text.size() * 2);
	for (const auto ch : text) {
		const auto code = ch.unicode();
		if (code < 128 && !ch.isLetterOrNumber() && !ch.isSpace()) {
			result.append(QChar('\\'));
		}
		result.append(ch);
	}
	return result;
}

std::shared_ptr<const Cache> buildCache() {
	const auto filters = Database::getAllRegexFilters();
	const auto exclusions = Database::getAllFiltersExclusions();

	std::vector<HashablePattern> shared;
	std::unordered_map<ID, std::vector<ReversiblePattern>> byDialogId;

	for (const auto &filter : filters) {
		if (!filter.enabled || filter.text.empty()) {
			continue;
		}

		int flags = UREGEX_MULTILINE;
		if (filter.caseInsensitive) flags |= UREGEX_CASE_INSENSITIVE;

		// LiteGram: plain keywords ("正则" unchecked) are escaped here,
		// so the stored text stays exactly what the user typed.
		auto source = QString::fromStdString(filter.text);
		if (!filter.regex) {
			source = EscapeLiteral(source);
		}

		auto status = U_ZERO_ERROR;
		const auto utf8 = source.toStdString();
		auto pattern = icu::RegexPattern::compile(
			icu::UnicodeString::fromUTF8(utf8),
			flags,
			status);

		if (!pattern) {
			continue;
		}
		if (U_FAILURE(status)) {
			delete pattern;
			continue;
		}

		auto reversible = ReversiblePattern{
			.pattern = std::shared_ptr<icu::RegexPattern>(pattern),
			.reversed = filter.reversed,
			.collapse = filter.collapse,
			.label = QString::fromStdString(filter.text),
		};
		if (filter.dialogId.has_value()) {
			byDialogId[filter.dialogId.value()].push_back(
				std::move(reversible));
		} else {
			shared.push_back({
				filter.id,
				std::move(reversible),
			});
		}
	}

	auto exclByDialogId = buildExclusions(exclusions, shared);
	auto result = std::make_shared<Cache>();
	result->sharedPatterns = std::move(shared);
	result->patternsByDialogId = std::move(byDialogId);
	result->exclusionsByDialogId = std::move(exclByDialogId);

	return result;
}

void rebuildCache() {
	std::lock_guard rebuildLock(rebuildMutex);
	auto next = buildCache();
	{
		std::lock_guard cacheLock(cacheMutex);
		std::lock_guard filteredLock(filteredMessagesMutex);
		cache = std::move(next);
		filteredMessages.clear();
		dialogsWithHiddenBlockedMessages.clear();
	}
}

std::unordered_map<long long, std::unordered_set<HashablePattern, PatternHasher>> buildExclusions(
	const std::vector<RegexFilterGlobalExclusion> &exclusions,
	const std::vector<HashablePattern> &shared) {
	std::unordered_map<long long, std::unordered_set<HashablePattern, PatternHasher>> exclusionsByDialogId;

	for (const auto &exclusion : exclusions) {
		auto &exclusionSet = exclusionsByDialogId[exclusion.dialogId];

		for (const auto &filter : shared) {
			if (filter.id == exclusion.filterId) {
				exclusionSet.insert(filter);
				break;
			}
		}
	}
	return exclusionsByDialogId;
}

std::shared_ptr<const Cache> snapshot() {
	{
		std::lock_guard lock(cacheMutex);
		if (cache) {
			return cache;
		}
	}

	std::lock_guard rebuildLock(rebuildMutex);
	{
		std::lock_guard lock(cacheMutex);
		if (cache) {
			return cache;
		}
	}

	auto next = buildCache();
	std::lock_guard lock(cacheMutex);
	if (!cache) {
		cache = std::move(next);
	}
	return cache;
}

std::optional<FiltersController::FilterVerdict> isFiltered(
		not_null<HistoryItem*> item) {
	std::lock_guard lock(filteredMessagesMutex);
	auto dialogIt = filteredMessages.find(item->history()->peer->id.value);

	if (dialogIt == filteredMessages.end()) {
		return std::nullopt;
	}

	const auto it = dialogIt->second.find(item->id.bare);
	if (it == dialogIt->second.end()) {
		return std::nullopt;
	}

	return it->second;
}

bool hasFilteredMessages(not_null<PeerData*> peer) {
	std::lock_guard lock(filteredMessagesMutex);
	if (dialogsWithHiddenBlockedMessages.contains(peer->id.value)) {
		return true;
	}
	const auto dialogIt = filteredMessages.find(peer->id.value);
	if (dialogIt == filteredMessages.end()) {
		return false;
	}
	for (const auto &entry : dialogIt->second) {
		if (entry.second.filtered) {
			return true;
		}
	}
	return false;
}

void putHiddenBlockedMessage(not_null<HistoryItem*> item) {
	std::lock_guard lock(filteredMessagesMutex);
	dialogsWithHiddenBlockedMessages.insert(item->history()->peer->id.value);
}

void putFiltered(
		not_null<HistoryItem*> item,
		const Data::Group *group,
		const FiltersController::FilterVerdict &res,
		const std::shared_ptr<const Cache> &matchedCache) {
	std::lock_guard cacheLock(cacheMutex);
	if (cache != matchedCache) {
		return;
	}

	std::lock_guard filteredLock(filteredMessagesMutex);
	filteredMessages[item->history()->peer->id.value][item->id.bare] = res;
	if (group && res.filtered) {
		// LiteGram: the whole album shares one verdict (hide or collapse).
		for (const auto& groupItem : group->items) {
			filteredMessages[item->history()->peer->id.value][groupItem->id.bare] = res;
		}
	}
}

void invalidateSingle(not_null<HistoryItem*> item) {
	const auto dialogIt = filteredMessages.find(item->history()->peer->id.value);

	if (dialogIt == filteredMessages.end()) {
		return;
	}

	const auto it = dialogIt->second.find(item->id.bare);
	if (it == dialogIt->second.end()) {
		return;
	}

	dialogIt->second.erase(it);
}

void invalidate(not_null<HistoryItem*> item) {
	std::lock_guard lock(filteredMessagesMutex);
	if (const auto group = item->history()->owner().groups().find(item)) {
		for (const auto& groupItem : group->items) {
			invalidateSingle(groupItem);
		}
	} else {
		invalidateSingle(item);
	}
}

}
