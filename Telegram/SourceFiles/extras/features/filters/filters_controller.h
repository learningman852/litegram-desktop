#pragma once

#include "unicode/regex.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace FiltersController {

bool isEnabled(not_null<PeerData*> peer);
bool isBlocked(not_null<HistoryItem*> item);
bool isBlocked(not_null<PeerData*> peer);
bool filtered(not_null<HistoryItem*> historyItem);
std::optional<bool> filteredMessagesShown(not_null<PeerData*> peer);
void toggleFilteredMessagesShown(not_null<PeerData*> peer);

void invalidate(not_null<HistoryItem*> item);

// LiteGram: "collapse" rules. A collapsed message is still reported by
// filtered() (so previews / notifications skip it), but its view keeps
// a one-line clickable placeholder instead of disappearing.
// Returns the placeholder text when the item should be drawn collapsed.
[[nodiscard]] std::optional<QString> collapsedText(
	not_null<HistoryItem*> item);
// LiteGram: un-collapse this message (and its album) until restart.
void expandCollapsed(not_null<HistoryItem*> item);

struct ReversiblePattern
{
	std::shared_ptr<icu::RegexPattern> pattern;
	bool reversed = false;
	bool collapse = false; // LiteGram
	QString label; // LiteGram: rule text shown in the placeholder
};

// LiteGram: result of matching one message against the rules.
struct FilterVerdict
{
	bool filtered = false;
	bool collapse = false;
	QString label;
};

struct HashablePattern
{
	std::vector<char> id;
	ReversiblePattern pattern;

	bool operator==(const HashablePattern &other) const {
		return id == other.id;
	}
};

struct PatternHasher
{
	std::size_t operator()(const HashablePattern &p) const {
		std::string_view view(p.id.data(), p.id.size());
		return std::hash<std::string_view>{}(view);
	}
};

}
