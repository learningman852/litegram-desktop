// LiteGram: AI ad detection, ported from the Python LiteGram (app/core.py ai_*).
//
// Flow: a message view is created -> noteViewed() queues it (per chat,
// 1s debounce, at most 20 per request) -> one request at a time through
// QNetworkAccessManager -> verdicts are cached by peer+msg in
// tdata/extras_ai_ads.json -> FiltersController::filtered() asks
// isHiddenAd() and hides the message exactly like a regex filter match.
#include "extras/features/ai_ads/ai_ads.h"

#include "extras/extras_settings.h"
#include "extras/features/filters/filters_cache_controller.h"
#include "base/timer.h"
#include "data/data_groups.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_web_page.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_reply_markup.h"
#include "main/main_session.h"
#include "settings.h"
#include "styles/style_menu_icons.h"
#include "ui/toast/toast.h"
#include "ui/widgets/popup_menu.h"
#include "rpl/event_stream.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AiAds {
namespace {

constexpr auto kBatchLimit = 20;
constexpr auto kDebounce = crl::time(1000);
constexpr auto kNextBatchDelay = crl::time(300);
constexpr auto kSaveDelay = crl::time(2000);
constexpr auto kRequestTimeout = 30000;
constexpr auto kCacheLimit = 20000;
constexpr auto kExamplesLimit = 300;
constexpr auto kShotAds = 12;
constexpr auto kShotOks = 8;
constexpr auto kMinTextLength = 6;

// Prompts are copied from the Python version so results stay comparable.
const auto kJevQuestion = u"Is this Telegram message an advertisement, spam or self-promotion? (这条 Telegram 消息是广告、引流或垃圾推广吗？)"_q;
const auto kJevCriteriaTrue = u"Promotes another channel/group/bot, asks to add contacts, sells accounts/top-ups/invoices/courses, gambling, porn funnels, crypto pump calls, paid tasks, sponsor ads, referral or invite codes (推广频道/群/机器人、引流加好友、代充代开卖号、博彩、色情引流、喊单、刷单、赞助、邀请码拉新)"_q;
const auto kJevCriteriaFalse = u"Normal chat, questions, news, the channel's own regular content, ordinary link sharing (正常聊天、提问、新闻、频道自己的正常内容、普通分享)"_q;
const auto kOpenAIPrompt = u"你是 Telegram 群聊/频道的广告识别器。判断每条消息是否是广告或垃圾推广：包括推广其他频道/群/机器人、引流加好友、卖课/卖号/代充/代开、博彩、色情引流、币圈拉盘喊单、刷单兼职、赞助商推广、带邀请码的拉新、与上下文无关的营销。正常聊天、新闻、正常分享链接、频道自己的正常内容不算广告。只输出 JSON：{\"ads\":[广告消息的 id 列表]}，不要输出其他内容。"_q;

struct Example {
	QString text;
	uint64 peer = 0;
	int64 date = 0;
};

using MsgMap = std::unordered_map<int64, bool>;

// Shared with isHiddenAd(), which may run on any thread.
struct Store {
	std::mutex mutex;
	bool loaded = false;
	std::unordered_map<uint64, MsgMap> verdicts; // model results
	std::unordered_map<uint64, MsgMap> marks; // manual marks
	std::unordered_set<uint64> peersWithAds;
	std::vector<Example> ads;
	std::vector<Example> oks;
};

Store &store() {
	static Store result;
	return result;
}

struct Candidate {
	int64 id = 0; // request id (representative message)
	std::vector<int64> ids; // whole album
	QString text;
};

struct PendingChat {
	uint64 peer = 0;
	QString title;
	std::vector<Candidate> items;
};

// Main thread only.
struct Network {
	std::unique_ptr<QNetworkAccessManager> manager;
	std::deque<PendingChat> queue;
	std::unordered_map<uint64, std::unordered_set<int64>> pending;
	bool busy = false;
	int failures = 0;
	crl::time pausedUntil = 0;
	bool quitting = false;
};

Network &network() {
	static Network result;
	return result;
}

std::atomic<bool> EnabledFlag = false;
std::atomic<bool> CollapseFlag = false; // LiteGram
bool ConfigLoaded = false;

rpl::event_stream<> &configStream() {
	static rpl::event_stream<> result;
	return result;
}

QString cachePath() {
	return cWorkingDir() + u"tdata/extras_ai_ads.json"_q;
}

QString key(uint64 peer, int64 msg) {
	return QString::number(peer) + ':' + QString::number(msg);
}

bool parseKey(const QString &value, uint64 &peer, int64 &msg) {
	const auto index = value.indexOf(':');
	if (index <= 0) {
		return false;
	}
	auto ok1 = false;
	auto ok2 = false;
	peer = value.left(index).toULongLong(&ok1);
	msg = value.mid(index + 1).toLongLong(&ok2);
	return ok1 && ok2;
}

void readMap(
		const QJsonObject &object,
		std::unordered_map<uint64, MsgMap> &to) {
	for (auto i = object.begin(); i != object.end(); ++i) {
		auto peer = uint64();
		auto msg = int64();
		if (parseKey(i.key(), peer, msg) && i.value().isBool()) {
			to[peer][msg] = i.value().toBool();
		}
	}
}

QJsonObject writeMap(const std::unordered_map<uint64, MsgMap> &from) {
	auto result = QJsonObject();
	for (const auto &[peer, messages] : from) {
		for (const auto &[msg, value] : messages) {
			result.insert(key(peer, msg), value);
		}
	}
	return result;
}

std::vector<Example> readExamples(const QJsonArray &array) {
	auto result = std::vector<Example>();
	for (const auto &value : array) {
		const auto object = value.toObject();
		const auto text = object.value(u"t"_q).toString();
		if (!text.isEmpty()) {
			result.push_back({
				text,
				object.value(u"chat"_q).toString().toULongLong(),
				int64(object.value(u"ts"_q).toDouble()),
			});
		}
	}
	return result;
}

QJsonArray writeExamples(const std::vector<Example> &list) {
	auto result = QJsonArray();
	for (const auto &example : list) {
		result.append(QJsonObject{
			{ u"t"_q, example.text },
			{ u"chat"_q, QString::number(example.peer) },
			{ u"ts"_q, double(example.date) },
		});
	}
	return result;
}

// Call with store().mutex locked.
void ensureLoadedLocked() {
	auto &s = store();
	if (s.loaded) {
		return;
	}
	s.loaded = true;
	auto file = QFile(cachePath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto root = QJsonDocument::fromJson(file.readAll()).object();
	readMap(root.value(u"verdicts"_q).toObject(), s.verdicts);
	readMap(root.value(u"marks"_q).toObject(), s.marks);
	s.ads = readExamples(root.value(u"ads"_q).toArray());
	s.oks = readExamples(root.value(u"oks"_q).toArray());
}

void trimLocked() {
	auto &s = store();
	auto total = 0;
	for (const auto &[peer, messages] : s.verdicts) {
		total += int(messages.size());
	}
	if (total <= kCacheLimit) {
		return;
	}
	// Drop the oldest (smallest) message ids first.
	auto all = std::vector<std::pair<int64, uint64>>();
	all.reserve(total);
	for (const auto &[peer, messages] : s.verdicts) {
		for (const auto &[msg, value] : messages) {
			all.emplace_back(msg, peer);
		}
	}
	std::sort(all.begin(), all.end());
	for (auto i = 0; i != total - kCacheLimit; ++i) {
		s.verdicts[all[i].second].erase(all[i].first);
	}
}

void saveNow() {
	auto bytes = QByteArray();
	{
		auto &s = store();
		std::lock_guard lock(s.mutex);
		ensureLoadedLocked();
		trimLocked();
		bytes = QJsonDocument(QJsonObject{
			{ u"verdicts"_q, writeMap(s.verdicts) },
			{ u"marks"_q, writeMap(s.marks) },
			{ u"ads"_q, writeExamples(s.ads) },
			{ u"oks"_q, writeExamples(s.oks) },
		}).toJson(QJsonDocument::Compact);
	}
	auto file = QFile(cachePath());
	if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		file.write(bytes);
	} else {
		LOG(("LiteGram AI ads: could not write %1").arg(cachePath()));
	}
}

base::Timer &saveTimer() {
	static base::Timer timer([] { saveNow(); });
	return timer;
}

void scheduleSave() {
	if (network().quitting) {
		saveNow();
		return;
	}
	if (!saveTimer().isActive()) {
		saveTimer().callOnce(kSaveDelay);
	}
}

void flushQueue();

base::Timer &queueTimer() {
	static base::Timer timer([] { flushQueue(); });
	return timer;
}

QNetworkAccessManager *manager() {
	auto &n = network();
	if (n.quitting) {
		return nullptr;
	}
	if (!n.manager) {
		n.manager = std::make_unique<QNetworkAccessManager>();
		// Static Qt objects must die before QApplication does.
		QObject::connect(
			qApp,
			&QCoreApplication::aboutToQuit,
			qApp,
			[] {
				auto &n = network();
				n.quitting = true;
				n.queue.clear();
				n.manager = nullptr;
				if (saveTimer().isActive()) {
					saveTimer().cancel();
					saveNow();
				}
			});
	}
	return n.manager.get();
}

uint64 peerKey(not_null<PeerData*> peer) {
	return peer->id.value;
}

std::vector<not_null<HistoryItem*>> albumOf(not_null<HistoryItem*> item) {
	if (const auto group = item->history()->owner().groups().find(item)) {
		auto result = std::vector<not_null<HistoryItem*>>();
		for (const auto &groupItem : group->items) {
			result.push_back(groupItem);
		}
		if (!result.empty()) {
			return result;
		}
	}
	return { item };
}

// Text as the Python version built it: text | buttons | forward | webpage.
QString collectText(not_null<HistoryItem*> item, bool &enough) {
	auto parts = QStringList();
	auto text = QString();
	for (const auto &part : albumOf(item)) {
		const auto value = part->originalText().text.trimmed();
		if (!value.isEmpty()) {
			if (!text.isEmpty()) {
				text += '\n';
			}
			text += value;
		}
	}
	auto buttons = QStringList();
	if (const auto markup = item->Get<HistoryMessageReplyMarkup>()) {
		for (const auto &row : markup->data.rows) {
			for (const auto &button : row) {
				auto value = button.text;
				if (button.type == HistoryMessageMarkupButton::Type::Url) {
					value += ' ' + QString::fromUtf8(button.data);
				}
				if (!value.trimmed().isEmpty()) {
					buttons.push_back(value.trimmed());
				}
			}
		}
	}
	enough = (text.size() >= kMinTextLength) || !buttons.isEmpty();
	if (!text.isEmpty()) {
		parts.push_back(text);
	}
	if (!buttons.isEmpty()) {
		parts.push_back(buttons.join(' '));
	}
	if (const auto forwarded = item->Get<HistoryMessageForwarded>()) {
		const auto name = forwarded->originalSender
			? forwarded->originalSender->name()
			: forwarded->originalHiddenSenderInfo
			? forwarded->originalHiddenSenderInfo->name
			: QString();
		if (!name.isEmpty()) {
			parts.push_back(u"转发自 "_q + name);
		}
	}
	if (const auto media = item->media()) {
		if (const auto page = media->webpage()) {
			const auto value = QString(page->title + ' ' + page->url).trimmed();
			if (!value.isEmpty()) {
				parts.push_back(value);
			}
		}
	}
	return parts.join(u" | "_q);
}

// Lowest priority wins nothing: manual marks first, then model verdicts.
std::optional<bool> verdictLocked(
		not_null<HistoryItem*> item,
		bool useModel) {
	auto &s = store();
	ensureLoadedLocked();
	const auto peer = peerKey(item->history()->peer);
	const auto album = albumOf(item);
	if (const auto i = s.marks.find(peer); i != s.marks.end()) {
		auto result = std::optional<bool>();
		for (const auto &part : album) {
			if (const auto j = i->second.find(part->id.bare)
				; j != i->second.end()) {
				if (j->second) {
					return true;
				}
				result = false;
			}
		}
		if (result) {
			return result;
		}
	}
	if (!useModel) {
		return std::nullopt;
	}
	if (const auto i = s.verdicts.find(peer); i != s.verdicts.end()) {
		auto result = std::optional<bool>();
		for (const auto &part : album) {
			if (const auto j = i->second.find(part->id.bare)
				; j != i->second.end()) {
				if (j->second) {
					return true;
				}
				result = false;
			}
		}
		return result;
	}
	return std::nullopt;
}

bool judgeable(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	if (peer->isUser()) {
		return false; // private chats, bots and saved messages
	}
	if (!item->isRegular()
		|| item->isService()
		|| item->out()
		|| item->isSponsored()) {
		return false;
	}
	if (const auto from = item->from(); from->isSelf()) {
		return false;
	}
	return true;
}

// The Python version only asked the model about groups and comment
// sections; channel posts got manual marks only.
bool modelApplies(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	if (peer->isBroadcast()) {
		return false;
	}
	if (item->isDiscussionPost()) {
		return false; // channel's own post mirrored into its discussion group
	}
	return true;
}

QJsonObject shotsForJev() {
	auto result = QJsonObject();
	auto &s = store();
	std::lock_guard lock(s.mutex);
	ensureLoadedLocked();
	const auto take = [](const std::vector<Example> &list, int count) {
		auto array = QJsonArray();
		const auto from = std::max(0, int(list.size()) - count);
		for (auto i = from; i < int(list.size()); ++i) {
			array.append(list[i].text.left(200));
		}
		return array;
	};
	if (!s.ads.empty()) {
		result.insert(u"ads_the_user_marked"_q, take(s.ads, kShotAds));
	}
	if (!s.oks.empty()) {
		result.insert(u"not_ads_the_user_marked"_q, take(s.oks, kShotOks));
	}
	return result;
}

QString shotsForOpenAI() {
	auto result = QString();
	auto &s = store();
	std::lock_guard lock(s.mutex);
	ensureLoadedLocked();
	const auto lines = [](const std::vector<Example> &list, int count) {
		auto out = QStringList();
		const auto from = std::max(0, int(list.size()) - count);
		for (auto i = from; i < int(list.size()); ++i) {
			out.push_back(u"- "_q
				+ QString(list[i].text.left(200)).replace('\n', ' '));
		}
		return out.join('\n');
	};
	if (!s.ads.empty()) {
		result += u"\n\n用户亲手标记过的广告（和这些相似的也算广告）：\n"_q;
		result += lines(s.ads, kShotAds);
	}
	if (!s.oks.empty()) {
		result += u"\n\n用户标记过「不是广告」的（类似的不要判成广告）：\n"_q;
		result += lines(s.oks, kShotOks);
	}
	return result;
}

QString openAIUrl(QString url) {
	while (url.endsWith('/')) {
		url.chop(1);
	}
	if (!url.endsWith(u"/chat/completions"_q)) {
		url += (url.endsWith(u"/v1"_q) || url.contains(u"deepseek"_q))
			? u"/chat/completions"_q
			: u"/v1/chat/completions"_q;
	}
	return url;
}

QJsonObject parseLooseObject(const QByteArray &text) {
	const auto from = text.indexOf('{');
	const auto till = text.lastIndexOf('}');
	if (from < 0 || till <= from) {
		return {};
	}
	return QJsonDocument::fromJson(text.mid(from, till - from + 1)).object();
}

using Verdicts = std::map<int64, bool>;

void sendBatch(
		const Config &cfg,
		const QString &title,
		const std::vector<Candidate> &batch,
		Fn<void(Verdicts)> done,
		Fn<void(QString)> fail) {
	const auto nam = manager();
	if (!nam) {
		fail(u"quitting"_q);
		return;
	}
	const auto jev = (cfg.provider == Provider::Jev);
	auto url = cfg.baseUrl.trimmed();
	if (url.isEmpty()) {
		url = DefaultBaseUrl(cfg.provider);
	}
	auto model = cfg.model.trimmed();
	if (model.isEmpty()) {
		model = DefaultModel(cfg.provider);
	}
	auto body = QJsonObject();
	if (jev) {
		// TypeSafe Jev (System One): one Noul per message, many per request.
		const auto shots = shotsForJev();
		auto questions = QJsonObject();
		for (const auto &item : batch) {
			auto instructions = shots;
			instructions.insert(u"message"_q, item.text.left(800));
			instructions.insert(u"question"_q, kJevQuestion);
			questions.insert(QString(u"m"_q + QString::number(item.id)), QJsonObject{
				{ u"type"_q, u"noul"_q },
				{ u"criteria"_q, QJsonObject{
					{ u"true"_q, kJevCriteriaTrue },
					{ u"false"_q, kJevCriteriaFalse },
				} },
				{ u"instructions"_q, instructions },
			});
		}
		body = QJsonObject{
			{ u"model"_q, model },
			{ u"state"_q, QJsonObject{
				{ u"source"_q, title.isEmpty()
					? u"Telegram group or channel"_q
					: title },
				{ u"task"_q, u"Judge each message on its own."_q },
			} },
			{ u"questions"_q, questions },
		};
	} else {
		auto lines = QStringList();
		for (const auto &item : batch) {
			lines.push_back(u"[id=%1] "_q.arg(item.id)
				+ QString(item.text).replace('\n', ' ').left(600));
		}
		body = QJsonObject{
			{ u"model"_q, model },
			{ u"temperature"_q, 0 },
			{ u"response_format"_q, QJsonObject{
				{ u"type"_q, u"json_object"_q },
			} },
			{ u"messages"_q, QJsonArray{
				QJsonObject{
					{ u"role"_q, u"system"_q },
					{ u"content"_q, QString(kOpenAIPrompt + shotsForOpenAI()) },
				},
				QJsonObject{
					{ u"role"_q, u"user"_q },
					{ u"content"_q, QString(u"来源：%1\n\n"_q.arg(title)
						+ lines.join('\n')) },
				},
			} },
		};
		url = openAIUrl(url);
	}

	auto request = QNetworkRequest(QUrl(url));
	request.setHeader(
		QNetworkRequest::ContentTypeHeader,
		u"application/json"_q);
	request.setRawHeader(
		"Authorization",
		QByteArray("Bearer ") + cfg.apiKey.trimmed().toUtf8());
	const auto reply = nam->post(
		request,
		QJsonDocument(body).toJson(QJsonDocument::Compact));

	const auto timer = new QTimer(reply);
	timer->setSingleShot(true);
	QObject::connect(timer, &QTimer::timeout, reply, [=] {
		if (reply->isRunning()) {
			reply->abort();
		}
	});
	timer->start(kRequestTimeout);

	auto ids = std::vector<int64>();
	for (const auto &item : batch) {
		ids.push_back(item.id);
	}
	const auto threshold = cfg.threshold;
	QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
		timer->stop();
		reply->deleteLater();
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		const auto bytes = reply->readAll();
		if (reply->error() != QNetworkReply::NoError || status != 200) {
			fail(u"HTTP %1 %2: %3"_q
				.arg(status)
				.arg(reply->errorString())
				.arg(QString::fromUtf8(bytes.left(200))));
			return;
		}
		const auto root = QJsonDocument::fromJson(bytes).object();
		auto result = Verdicts();
		if (jev) {
			const auto answers = root.value(u"answers"_q).toObject();
			if (answers.isEmpty()) {
				fail(u"Jev: no answers: "_q
					+ QString::fromUtf8(bytes.left(200)));
				return;
			}
			for (const auto id : ids) {
				const auto value = answers.value(QString(u"m"_q + QString::number(id)))
					.toObject().value(u"noul"_q);
				result[id] = value.isDouble()
					&& (value.toDouble() >= threshold);
			}
		} else {
			const auto content = root.value(u"choices"_q).toArray()
				.at(0).toObject().value(u"message"_q).toObject()
				.value(u"content"_q).toString();
			const auto parsed = parseLooseObject(content.toUtf8());
			if (!parsed.contains(u"ads"_q)) {
				fail(u"OpenAI: bad answer: "_q + content.left(200));
				return;
			}
			auto ads = std::unordered_set<int64>();
			for (const auto &value : parsed.value(u"ads"_q).toArray()) {
				ads.insert(value.isString()
					? value.toString().toLongLong()
					: int64(value.toDouble()));
			}
			for (const auto id : ids) {
				result[id] = ads.contains(id);
			}
		}
		done(std::move(result));
	});
}

void releasePending(uint64 peer, const std::vector<Candidate> &batch) {
	auto &n = network();
	const auto i = n.pending.find(peer);
	if (i == n.pending.end()) {
		return;
	}
	for (const auto &item : batch) {
		for (const auto id : item.ids) {
			i->second.erase(id);
		}
	}
}

void flushQueue() {
	auto &n = network();
	if (n.busy || n.queue.empty() || n.quitting) {
		return;
	}
	const auto cfg = config();
	if (!cfg.enabled || cfg.apiKey.trimmed().isEmpty()) {
		n.queue.clear();
		n.pending.clear();
		return;
	}
	const auto now = crl::now();
	if (n.pausedUntil > now) {
		queueTimer().callOnce(n.pausedUntil - now);
		return;
	}
	auto &chat = n.queue.front();
	const auto peer = chat.peer;
	const auto title = chat.title;
	const auto count = std::min(int(chat.items.size()), kBatchLimit);
	auto batch = std::vector<Candidate>(
		chat.items.begin(),
		chat.items.begin() + count);
	chat.items.erase(chat.items.begin(), chat.items.begin() + count);
	if (chat.items.empty()) {
		n.queue.pop_front();
	}
	if (batch.empty()) {
		queueTimer().callOnce(kNextBatchDelay);
		return;
	}
	n.busy = true;
	const auto next = [] {
		auto &n = network();
		n.busy = false;
		if (!n.queue.empty() && !n.quitting) {
			queueTimer().callOnce(kNextBatchDelay);
		}
	};
	sendBatch(cfg, title, batch, [=](Verdicts result) {
		auto &n = network();
		n.failures = 0;
		auto hit = false;
		{
			auto &s = store();
			std::lock_guard lock(s.mutex);
			ensureLoadedLocked();
			auto &verdicts = s.verdicts[peer];
			for (const auto &item : batch) {
				const auto i = result.find(item.id);
				const auto isAd = (i != result.end()) && i->second;
				for (const auto id : item.ids) {
					verdicts[id] = isAd;
				}
				hit = hit || isAd;
			}
		}
		releasePending(peer, batch);
		scheduleSave();
		if (hit) {
			// Same signal regex filters use: views re-ask filtered().
			FiltersCacheController::fireUpdate();
		}
		next();
	}, [=](QString error) {
		auto &n = network();
		// Silent, with exponential back-off (30s .. 10min).
		++n.failures;
		const auto delay = std::min(
			crl::time(30000) << std::min(n.failures - 1, 5),
			crl::time(600000));
		n.pausedUntil = crl::now() + delay;
		LOG(("LiteGram AI ads: request failed (%1), paused %2s: %3"
			).arg(n.failures).arg(delay / 1000).arg(error));
		releasePending(peer, batch);
		next();
	});
}

void notifyChanged() {
	configStream().fire({});
	FiltersCacheController::fireUpdate();
}

QString providerKey(Provider provider) {
	return (provider == Provider::OpenAI) ? u"openai"_q : u"jev"_q;
}

} // namespace

QString DefaultBaseUrl(Provider provider) {
	return (provider == Provider::OpenAI)
		? u"https://api.openai.com/v1"_q
		: u"https://api.typesafe.ai/v1/systemone"_q;
}

QString DefaultModel(Provider provider) {
	return (provider == Provider::OpenAI)
		? u"gpt-4o-mini"_q
		: u"jev-latest"_q;
}

Config config() {
	const auto &j = ExtrasSettings::getInstance().aiAds();
	auto result = Config();
	if (j.is_object()) {
		const auto str = [&](const char *name) {
			const auto i = j.find(name);
			return (i != j.end() && i->is_string())
				? QString::fromStdString(i->get<std::string>())
				: QString();
		};
		if (const auto i = j.find("enabled"); i != j.end() && i->is_boolean()) {
			result.enabled = i->get<bool>();
		}
		result.provider = (str("provider") == u"openai"_q)
			? Provider::OpenAI
			: Provider::Jev;
		result.baseUrl = str("baseUrl");
		result.apiKey = str("apiKey");
		result.model = str("model");
		result.action = str("action");
		if (const auto i = j.find("threshold"); i != j.end() && i->is_number()) {
			result.threshold = i->get<double>();
		}
	}
	if (result.baseUrl.isEmpty()) {
		result.baseUrl = DefaultBaseUrl(result.provider);
	}
	if (result.model.isEmpty()) {
		result.model = DefaultModel(result.provider);
	}
	if (result.action.isEmpty()) {
		result.action = u"hide"_q;
	}
	if (result.threshold <= 0. || result.threshold > 1.) {
		result.threshold = 0.7;
	}
	EnabledFlag = result.enabled;
	CollapseFlag = (result.action == u"collapse"_q); // LiteGram
	ConfigLoaded = true;
	return result;
}

void setConfig(const Config &value) {
	auto j = nlohmann::json::object();
	j["enabled"] = value.enabled;
	j["provider"] = providerKey(value.provider).toStdString();
	j["baseUrl"] = value.baseUrl.trimmed().toStdString();
	j["apiKey"] = value.apiKey.trimmed().toStdString();
	j["model"] = value.model.trimmed().toStdString();
	j["action"] = (value.action.isEmpty() ? u"hide"_q : value.action)
		.toStdString();
	j["threshold"] = value.threshold;
	ExtrasSettings::getInstance().setAiAds(std::move(j));
	EnabledFlag = value.enabled;
	CollapseFlag = (value.action == u"collapse"_q); // LiteGram
	ConfigLoaded = true;
	if (!value.enabled) {
		auto &n = network();
		n.queue.clear();
		n.pending.clear();
	}
	notifyChanged();
}

rpl::producer<> configChanges() {
	return configStream().events();
}

bool enabled() {
	if (!ConfigLoaded) {
		(void)config();
	}
	return EnabledFlag.load();
}

bool collapseAds() {
	if (!ConfigLoaded
		&& QThread::currentThread() == QCoreApplication::instance()->thread()) {
		(void)config();
	}
	return CollapseFlag.load();
}

bool isHiddenAd(not_null<HistoryItem*> item) {
	if (!ConfigLoaded
		&& QThread::currentThread() == QCoreApplication::instance()->thread()) {
		(void)config();
	}
	if (!EnabledFlag.load()) {
		return false;
	}
	if (item->out() || !item->isRegular()) {
		return false;
	}
	const auto peer = item->history()->peer;
	if (peer->isUser()) {
		return false;
	}
	const auto useModel = modelApplies(item);
	auto &s = store();
	std::lock_guard lock(s.mutex);
	const auto result = verdictLocked(item, useModel).value_or(false);
	if (result) {
		s.peersWithAds.insert(peerKey(peer));
	}
	return result;
}

bool hasHiddenAds(not_null<PeerData*> peer) {
	if (!EnabledFlag.load()) {
		return false;
	}
	auto &s = store();
	std::lock_guard lock(s.mutex);
	return s.peersWithAds.contains(peerKey(peer));
}

void noteViewed(not_null<HistoryItem*> item) {
	if (!enabled() || !judgeable(item) || !modelApplies(item)) {
		return;
	}
	const auto peer = item->history()->peer;
	const auto peerId = peerKey(peer);
	const auto album = albumOf(item);
	auto &n = network();
	if (n.quitting) {
		return;
	}
	{
		auto &s = store();
		std::lock_guard lock(s.mutex);
		if (verdictLocked(item, true).has_value()) {
			return;
		}
	}
	auto &pending = n.pending[peerId];
	for (const auto &part : album) {
		if (pending.contains(part->id.bare)) {
			return;
		}
	}
	auto enough = false;
	const auto text = collectText(item, enough);
	if (!enough) {
		return;
	}
	const auto cfg = config();
	if (cfg.apiKey.trimmed().isEmpty()) {
		return;
	}
	auto candidate = Candidate{ .id = item->id.bare, .text = text };
	for (const auto &part : album) {
		candidate.ids.push_back(part->id.bare);
		pending.insert(part->id.bare);
	}
	auto i = std::find_if(n.queue.begin(), n.queue.end(), [&](
			const PendingChat &chat) {
		return chat.peer == peerId;
	});
	if (i == n.queue.end()) {
		n.queue.push_back({ .peer = peerId, .title = peer->name() });
		i = n.queue.end() - 1;
	}
	i->items.push_back(std::move(candidate));
	// Debounce: restart the 1s window on every new message.
	queueTimer().callOnce(kDebounce);
}

std::optional<bool> effectiveVerdict(not_null<HistoryItem*> item) {
	const auto useModel = modelApplies(item);
	auto &s = store();
	std::lock_guard lock(s.mutex);
	return verdictLocked(item, useModel);
}

void mark(not_null<HistoryItem*> item, bool isAd) {
	const auto peer = item->history()->peer;
	const auto peerId = peerKey(peer);
	auto enough = false;
	auto text = QString();
	for (const auto &part : albumOf(item)) {
		text = part->originalText().text.trimmed();
		if (!text.isEmpty()) {
			break;
		}
	}
	if (text.isEmpty()) {
		text = collectText(item, enough).trimmed();
	}
	{
		auto &s = store();
		std::lock_guard lock(s.mutex);
		ensureLoadedLocked();
		auto &marks = s.marks[peerId];
		for (const auto &part : albumOf(item)) {
			marks[part->id.bare] = isAd;
		}
		if (isAd) {
			s.peersWithAds.insert(peerId);
		}
		if (text.size() >= 4) {
			const auto remove = [&](std::vector<Example> &list) {
				list.erase(std::remove_if(list.begin(), list.end(), [&](
						const Example &e) {
					return e.text == text.left(600);
				}), list.end());
			};
			remove(s.ads);
			remove(s.oks);
			auto &list = isAd ? s.ads : s.oks;
			list.push_back({
				text.left(600),
				peerId,
				int64(QDateTime::currentSecsSinceEpoch()),
			});
			if (int(list.size()) > kExamplesLimit) {
				list.erase(
					list.begin(),
					list.begin() + (int(list.size()) - kExamplesLimit));
			}
		}
	}
	scheduleSave();
	FiltersCacheController::fireUpdate();
	Ui::Toast::Show(isAd
		? u"已标记为广告，以后会作为样例让 AI 学习"_q
		: u"已标记为不是广告"_q);
}

void addContextMenuActions(
		not_null<Ui::PopupMenu*> menu,
		HistoryItem *raw) {
	if (!raw || !enabled()) {
		return;
	}
	const auto item = not_null<HistoryItem*>(raw);
	if (!judgeable(item)) {
		return;
	}
	const auto isAd = effectiveVerdict(item).value_or(false);
	const auto session = base::make_weak(&item->history()->peer->session());
	const auto itemId = item->fullId();
	menu->addAction(
		isAd ? u"标记为不是广告"_q : u"标记为广告"_q,
		[=] {
			if (const auto strong = session.get()) {
				if (const auto target = strong->data().message(itemId)) {
					mark(target, !isAd);
				}
			}
		},
		isAd ? &st::menuIconReportAntiSpam : &st::menuIconBlock);
}

void clearCache() {
	{
		auto &s = store();
		std::lock_guard lock(s.mutex);
		ensureLoadedLocked();
		s.verdicts.clear();
		s.peersWithAds.clear();
	}
	auto &n = network();
	n.queue.clear();
	n.pending.clear();
	scheduleSave();
	FiltersCacheController::fireUpdate();
	configStream().fire({});
}

void clearMarks() {
	{
		auto &s = store();
		std::lock_guard lock(s.mutex);
		ensureLoadedLocked();
		s.marks.clear();
		s.ads.clear();
		s.oks.clear();
		s.peersWithAds.clear();
	}
	scheduleSave();
	FiltersCacheController::fireUpdate();
	configStream().fire({});
}

int cachedCount() {
	auto &s = store();
	std::lock_guard lock(s.mutex);
	ensureLoadedLocked();
	auto result = 0;
	for (const auto &[peer, messages] : s.verdicts) {
		result += int(messages.size());
	}
	return result;
}

int marksCount() {
	auto &s = store();
	std::lock_guard lock(s.mutex);
	ensureLoadedLocked();
	auto result = 0;
	for (const auto &[peer, messages] : s.marks) {
		result += int(messages.size());
	}
	return result;
}

void testConnection(Fn<void(QString)> done) {
	const auto cfg = config();
	if (cfg.apiKey.trimmed().isEmpty()) {
		done(u"还没填 API Key"_q);
		return;
	}
	auto batch = std::vector<Candidate>{
		{ .id = 1, .ids = { 1 }, .text = u"加我飞机 @xxxx 高价收U 秒到账，代开各类发票，进群领红包"_q },
		{ .id = 2, .ids = { 2 }, .text = u"今晚有人一起去吃饭吗"_q },
	};
	sendBatch(cfg, u"测试"_q, batch, [=](Verdicts result) {
		const auto i = result.find(1);
		done((i != result.end() && i->second)
			? QString()
			: u"接口通了，但模型没认出测试广告，换个模型试试"_q);
	}, [=](QString error) {
		done(error);
	});
}

} // namespace AiAds
