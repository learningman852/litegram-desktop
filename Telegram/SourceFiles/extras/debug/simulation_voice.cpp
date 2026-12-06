#ifdef _DEBUG
#include "extras/debug/simulation_voice.h"

#include "extras/debug/commands/commands_internal.h"
#include "extras/debug/debug_login.h"
#include "extras/debug/simulation_scenarios.h"
#include "extras/ui/voice_record_capsule.h"
#include "chat_helpers/compose/compose_show.h"
#include "core/application.h"
#include "history/view/controls/history_view_voice_live_text.h"
#include "history/view/controls/history_view_voice_record_bar.h"
#include "main/main_session.h"
#include "mainwidget.h"
#include "settings.h"
#include "settings/sections/settings_dictation.h"
#include "speech/speech_catalog.h"
#include "speech/speech_recognizer.h"
#include "ui/layers/generic_box.h"
#include "window/window_session_controller.h"

#include <QtCore/QPointer>

namespace ExtrasDebug {
namespace {

using Json = nlohmann::json;
using Bar = HistoryView::Controls::VoiceRecordBar;
using Phase = ExtrasUi::VoiceRecordCapsule::State;

[[nodiscard]] Speech::ModelList modelList() {
	auto result = Speech::ModelList();
	const auto add = [&](QString base, std::vector<QString> codes, int64 size) {
		const auto index = int(result.models.size());
		result.routes.emplace(base, index);
		result.rows.push_back({ base, index });
		// 不登记下载条目，正式 Store 会拒绝这些内存目录项的下载请求。
		result.models.push_back({
			.key = u"simulation-voice-"_q + base,
			.codes = codes,
			.effectiveCodes = std::move(codes),
			.bases = { base },
			.document = { .size = size },
			.listed = true,
		});
	};
	add(u"en"_q, { u"en-US"_q, u"en-GB"_q }, 30 * 1024 * 1024);
	add(u"zh"_q, { u"zh-Hans"_q, u"zh-Hant"_q }, 46 * 1024 * 1024);
	add(u"de"_q, { u"de"_q }, 28 * 1024 * 1024);
	add(u"es"_q, { u"es"_q }, 32 * 1024 * 1024);
	return result;
}

[[nodiscard]] QString sampleText() {
	return u"The meeting starts at ten. Please bring the updated notes. "
		"We can review the recording, edit this transcript, and choose "
		"whether to send a voice message or text."_q;
}

[[nodiscard]] Speech::Recognizer::DebugInput inputFor(const QString &text) {
	auto result = Speech::Recognizer::DebugInput{ .language = u"en"_q };
	const auto words = text.split(u' ', Qt::SkipEmptyParts);
	const auto count = int(words.size());
	for (auto i = 0; i != count; ++i) {
		result.units.push_back({
			.text = words[i],
			.start = 12. * i / count,
			.end = 12. * (i + 1) / count,
		});
	}
	return result;
}

[[nodiscard]] const char *phaseName(Phase phase) {
	switch (phase) {
	case Phase::Recording: return "recording";
	case Phase::Paused: return "paused";
	case Phase::Ready: return "ready";
	}
	Unexpected("Invalid voice simulation phase.");
}

[[nodiscard]] Json geometry(QRect rect) {
	return Json{
		{ "x", rect.x() }, { "y", rect.y() },
		{ "width", rect.width() }, { "height", rect.height() },
	};
}

[[nodiscard]] Bar *activeBar(not_null<Main::Session*> session) {
	const auto controller = session->tryResolveWindow();
	if (!controller) {
		return nullptr;
	}
	for (const auto widget : controller->content()->findChildren<QWidget*>()) {
		const auto bar = dynamic_cast<Bar*>(widget);
		if (bar && bar->parentWidget()->isVisible()) {
			return bar;
		}
	}
	return nullptr;
}

} // namespace

class VoiceSimulation final : public QObject {
public:
	explicit VoiceSimulation(not_null<Main::Session*> session)
	: QObject(session->tryResolveWindow()->content())
	, _session(session)
	, _catalogLifetime(Core::App().speechCatalog().overrideForDebug(
		session,
		modelList())) {
		session->lifetime().add([weak = QPointer<VoiceSimulation>(this)] {
			delete weak.data();
		});
	}

	~VoiceSimulation() {
		closeRecording();
		_box = nullptr;
	}

	void showSettings(bool info) {
		const auto show = _session->tryResolveWindow()->uiShow();
		_box = info
			? show->show(Box(Settings::DictationInfoBox))
			: show->show(Box(Settings::DictationBox, show));
		_box->setObjectName(info
			? u"simulation.voice.info"_q
			: u"simulation.voice.settings"_q);
	}

	[[nodiscard]] bool showRecording(
			Phase phase,
			const QString &text,
			Bar *target = nullptr) {
		_box = nullptr;
		if (target && target != _bar.data()) {
			closeRecording();
		}
		if (!_bar || !_bar->_capsule || !_bar->_liveText) {
			const auto bar = target ? target : activeBar(_session);
			if (!bar || bar->isActive()) {
				return false;
			}
			_bar = bar;
			prepareRecording(text);
		} else if (!text.isNull()) {
			setText(text);
		}
		setPhase(phase);
		return true;
	}

	void setText(const QString &text) {
		const auto bar = _bar.data();
		bar->_liveText = nullptr;
		bar->_recognizer->setDebugInput(inputFor(text));
		bar->initLiveText([=](QString sent) {
			_sentText = std::move(sent);
			++_textSends;
		});
		if (_phase != Phase::Recording) {
			bar->_liveText->pause();
		}
	}

	void setExpanded(bool expanded) {
		_bar->_liveText->setExpanded(expanded);
	}

	[[nodiscard]] bool hasRecording() const {
		return _bar && _bar->_capsule && _bar->_liveText;
	}

	[[nodiscard]] Json state() const {
		auto result = Json{
			{ "active", true },
			{ "catalogModels", Core::App().speechCatalog().list().models.size() },
			{ "settingsOpen", bool(_box) },
			{ "recording", hasRecording() },
			{ "voiceSends", _voiceSends },
			{ "textSends", _textSends },
			{ "sentText", _sentText.toStdString() },
		};
		if (!hasRecording()) {
			return result;
		}
		const auto bar = _bar.data();
		const auto capsule = bar->_capsule.get();
		const auto live = bar->_liveText.get();
		const auto capsuleRect = QRect(
			capsule->mapTo(bar->_outerContainer, QPoint()),
			capsule->size());
		result["phase"] = phaseName(_phase);
		result["capsule"] = geometry(capsuleRect);
		result["transcript"] = geometry(live->geometry());
		result["transcriptVisible"] = !live->isHidden();
		result["expanded"] = live->expanded();
		result["separateControls"] = live->isHidden()
			|| live->geometry().bottom() < capsuleRect.top();
		result["recognizedText"] = bar->_recognizer->text().toStdString();
		result["playing"] = _preview.playing;
		result["progress"] = _preview.progress;
		result["trimLeft"] = _preview.trimLeft;
		result["trimRight"] = _preview.trimRight;
		return result;
	}

private:
	void prepareRecording(const QString &text) {
		const auto bar = _bar.data();
		bar->discardRecognition();
		bar->_recognizer = std::make_unique<Speech::Recognizer>(
			_session,
			inputFor(text.isNull() ? sampleText() : text));
		_preview = { .duration = 12000, .progress = .35 };
		for (auto i = 0; i != 120; ++i) {
			_preview.waveform.push_back(char(4 + (i * 7) % 27));
		}
		_phase = Phase::Recording;
		bar->initCapsule({
			.cancel = [=] { closeRecording(); },
			.pause = [=] {
				setPhase(_phase == Phase::Recording
					? Phase::Paused : Phase::Recording);
			},
			.confirm = [=] {
				if (_phase == Phase::Ready) {
					++_voiceSends;
				} else {
					setPhase(Phase::Ready);
				}
			},
			.play = [=] { _preview.playing = !_preview.playing; },
			.beginSeek = [=] { _preview.playing = false; },
			.seek = [=](float64 progress) { _preview.progress = progress; },
			.trim = [=](float64 left, float64 right) {
				_preview.trimLeft = left;
				_preview.trimRight = right;
				bar->_liveText->setTrim({
					.from = left * _preview.duration / 1000.,
					.till = right * _preview.duration / 1000.,
				}, false);
			},
			.preview = [=] { return _preview; },
		});
		bar->_capsule->setOnceAllowed(true);
		bar->initLiveText([=](QString sent) {
			_sentText = std::move(sent);
			++_textSends;
		});
		bar->show();
		bar->updateLockGeometry();
		bar->orderControls();
		bar->_capsule->updateLevel(7000, _preview.duration);
	}

	void setPhase(Phase phase) {
		if (_phase != phase) {
			const auto live = _bar->_liveText.get();
			if (phase == Phase::Recording) {
				live->resume(0.);
			} else if (_phase == Phase::Recording) {
				_bar->_recognizer->stop();
				live->pause();
			}
		}
		_phase = phase;
		_preview.playing = false;
		_bar->_capsule->setState(phase);
		_bar->updateLockGeometry();
		_bar->orderControls();
	}

	void closeRecording() {
		if (const auto bar = _bar.data()) {
			bar->_settingsBox = nullptr;
			bar->hideFast();
			_bar = nullptr;
		}
	}

	const not_null<Main::Session*> _session;
	QPointer<Bar> _bar;
	Ui::BoxPointer _box;
	ExtrasUi::VoiceRecordPreview _preview;
	Phase _phase = Phase::Recording;
	QString _sentText;
	int _voiceSends = 0;
	int _textSends = 0;
	rpl::lifetime _catalogLifetime;
};

namespace {

QPointer<VoiceSimulation> Sample;

[[nodiscard]] VoiceSimulation &sampleFor(not_null<Main::Session*> session) {
	if (!Sample) {
		Sample = new VoiceSimulation(session);
	}
	return *Sample;
}

} // namespace

bool canSimulateVoiceRecording(not_null<Main::Session*> session) {
	return cDebugProfile() && cDebugOffline() && isSimulationSession(session);
}

bool interceptVoiceRecording(
		not_null<Main::Session*> session,
		not_null<HistoryView::Controls::VoiceRecordBar*> bar) {
	if (!canSimulateVoiceRecording(session)) {
		return false;
	}
	if (session->tryResolveWindow()) {
		[[maybe_unused]] const auto shown = sampleFor(session).showRecording(
			Phase::Recording, QString(), bar.get());
	}
	return true;
}

namespace Commands {

Result simulateVoice(const QStringList &args) {
	const auto mode = args.empty() ? u"show"_q : args.front();
	const auto recording = (mode == u"recording"_q)
		|| (mode == u"paused"_q) || (mode == u"ready"_q);
	const auto valid = recording || mode == u"show"_q || mode == u"info"_q
		|| mode == u"state"_q || mode == u"collapse"_q || mode == u"expand"_q
		|| mode == u"text"_q || mode == u"close"_q;
	if (!valid || (mode == u"text"_q && args.size() != 2)
		|| (args.size() > ((recording || mode == u"text"_q) ? 2 : 1))) {
		return Result::Err(u"usage: simulation.voice [show|info|recording [text]|paused [text]|ready [text]|state|collapse|expand|text <text>|close]"_q);
	}
	const auto session = ActiveSession();
	if (!session || !canSimulateVoiceRecording(session)) {
		return Result::Err(u"an isolated offline simulation profile is required"_q);
	}
	if (mode == u"close"_q) {
		delete Sample.data();
		return Result::Ok(Compact(Json{ { "active", false } }));
	} else if (mode == u"state"_q) {
		return Result::Ok(Compact(Sample
			? Sample->state() : Json{ { "active", false } }));
	}
	if (!session->tryResolveWindow()) {
		return Result::Err(u"simulation window not found"_q);
	}
	auto &sample = sampleFor(session);
	if (mode == u"show"_q || mode == u"info"_q) {
		sample.showSettings(mode == u"info"_q);
	} else if (recording) {
		if (!activeBar(session)) {
			const auto opened = openSimulationScene({ u"private"_q });
			if (!opened.ok) {
				return opened;
			}
		}
		const auto phase = mode == u"paused"_q ? Phase::Paused
			: mode == u"ready"_q ? Phase::Ready : Phase::Recording;
		if (!sample.showRecording(phase, args.size() == 2 ? args[1] : QString())) {
			return Result::Err(u"an idle voice recording bar is required"_q);
		}
	} else if (!sample.hasRecording()) {
		return Result::Err(u"open a recording sample with simulation.voice recording first"_q);
	} else if (mode == u"text"_q) {
		sample.setText(args[1]);
	} else {
		sample.setExpanded(mode == u"expand"_q);
	}
	return Result::Ok(Compact(sample.state()));
}

} // namespace Commands
} // namespace ExtrasDebug
#endif
