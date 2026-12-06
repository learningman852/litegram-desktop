/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "media/view/media_view_playback_controls.h"

#include "lang/lang_keys.h"
#include "media/audio/media_audio.h"
#include "media/player/media_player_button.h"
#include "media/player/media_player_dropdown.h"
#include "media/view/media_view_playback_progress.h"
#include "ui/effects/fade_animation.h"
#include "ui/text/format_values.h"
#include "ui/widgets/menu/menu_item_base.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/continuous_sliders.h"
#include "ui/widgets/cross_fade_label.h"
#include "ui/widgets/labels.h"
#include "extras/ui/utils/extras_tooltip.h"
#include "ui/painter.h"

#include "styles/style_media_view.h"
#include "styles/style_extras_styles.h"

namespace Media {
namespace View {
namespace  {

constexpr auto kEps = 0.005;

} // namespace

PlaybackControls::PlaybackControls(
	QWidget *parent,
	not_null<Delegate*> delegate,
	const style::ExtrasViewerPlayback &st)
: RpWidget(parent)
, _delegate(delegate)
, _st(st)
, _speedControllable(Media::Audio::SupportsSpeedControl())
, _qualitiesList(_delegate->playbackControlsQualities())
, _playPauseResume(this, _st.play)
, _playbackSlider(this, _st.slider)
, _playbackProgress(std::make_unique<PlaybackProgress>())
, _volumeToggle(this, _st.volume)
, _volumeController(this, _st.slider)
, _speedToggle((_speedControllable || !_qualitiesList.empty())
	? object_ptr<Player::SettingsButton>(this, _st.settings)
	: nullptr)
, _fullScreenToggle(this, _st.fullScreen)
, _pictureInPicture(this, _st.pip)
, _playedAlready(this, _st.progress)
, _toPlayLeft(this, _st.progress)
, _speedController(_speedToggle
	? std::make_unique<Player::SpeedController>(
		_speedToggle.data(),
		_speedToggle->st(),
		parent,
		[=](bool) {},
		(_speedControllable
			? [=](bool lastNonDefault) {
				return speedLookup(lastNonDefault);
			}
			: Fn<float64(bool)>()),
		(_speedControllable
			? [=](float64 speed) { saveSpeed(speed); }
			: Fn<void(float64)>()),
		_qualitiesList,
		[=] { return _delegate->playbackControlsCurrentQuality(); },
		[=](Media::VideoQuality quality) { saveQuality(quality); })
	: nullptr)
, _fadeAnimation(std::make_unique<Ui::FadeAnimation>(this)) {
	_fadeAnimation->show();
	_fadeAnimation->setFinishedCallback([=] {
		fadeFinished();
	});
	_fadeAnimation->setUpdatedCallback([=](float64 opacity) {
		fadeUpdated(opacity);
	});
	setObjectName(u"media.playbackControls"_q);
	_speedToggle->setObjectName(u"media.playbackSettings"_q);

	_speedToggle->setSpeed(_speedControllable
		? _delegate->playbackControlsCurrentSpeed(false)
		: 1.);
	updateSpeedToggleQuality();

	if (const auto controller = _speedController.get()) {
		// 查看器里的设置菜单必须点击才弹出，避免划过时误触。
		controller->setShowOnHover(false);
		controller->usePopupMenu();
		controller->menuToggledValue(
		) | rpl::on_next([=](bool toggled) {
			_speedToggle->setActive(toggled);
		}, _speedToggle->lifetime());
	}

	_pictureInPicture->addClickHandler([=] {
		_delegate->playbackControlsToPictureInPicture();
	});

	_volumeController->setValue(_delegate->playbackControlsCurrentVolume());
	_volumeController->setChangeProgressCallback([=](float64 value) {
		_delegate->playbackControlsVolumeChanged(value);
		updateVolumeToggleIcon();
	});
	_volumeController->setChangeFinishedCallback([=](float64) {
		_delegate->playbackControlsVolumeChangeFinished();
	});
	updateVolumeToggleIcon();
	_volumeToggle->setClickedCallback([=] {
		_delegate->playbackControlsVolumeToggled();
		_volumeController->setValue(_delegate->playbackControlsCurrentVolume());
		updateVolumeToggleIcon();
	});

	_playPauseResume->addClickHandler([=] {
		if (_showPause) {
			_delegate->playbackControlsPause();
		} else {
			_delegate->playbackControlsPlay();
		}
	});
	_fullScreenToggle->addClickHandler([=] {
		if (_inFullScreen) {
			_delegate->playbackControlsFromFullScreen();
		} else {
			_delegate->playbackControlsToFullScreen();
		}
	});

	_playbackProgress->setValueChangedCallback([=](
			float64 value,
			float64 receivedTill) {
		_playbackSlider->setValue(value, receivedTill);
	});
	_playbackSlider->setChangeProgressCallback([=](float64 value) {
		_playbackProgress->setValue(value, false);

		// This may destroy PlaybackControls.
		handleSeekProgress(value);
	});
	_playbackSlider->setChangeFinishedCallback([=](float64 value) {
		_playbackProgress->setValue(value, false);
		handleSeekFinished(value);
	});

	setupTooltips();
}

// 提示文字在显示时读取，跟随播放、静音和全屏状态；与聊天顶栏的提示间距一致。
void PlaybackControls::setupTooltips() {
	const auto install = [](not_null<Ui::RpWidget*> widget, auto text) {
		ExtrasUi::installTooltip(widget, std::move(text), st::topBarTooltip);
	};
	install(_playPauseResume.data(), [=] {
		return _showPause
			? tr::extras_ViewerPause(tr::now)
			: tr::extras_ViewerPlay(tr::now);
	});
	install(_volumeToggle.data(), [=] {
		return (_delegate->playbackControlsCurrentVolume() > 0.)
			? tr::extras_ViewerMute(tr::now)
			: tr::extras_ViewerUnmute(tr::now);
	});
	install(_fullScreenToggle.data(), [=] {
		return _inFullScreen
			? tr::extras_ViewerExitFullScreen(tr::now)
			: tr::extras_ViewerFullScreen(tr::now);
	});
	install(_pictureInPicture.data(), [] {
		return tr::extras_ViewerPictureInPicture(tr::now);
	});
	if (_speedToggle) {
		install(_speedToggle.data(), [] {
			return tr::extras_ViewerPlaybackSettings(tr::now);
		});
	}
}

void PlaybackControls::handleSeekProgress(float64 progress) {
	if (!_lastDurationMs) return;

	const auto positionMs = std::clamp(
		static_cast<crl::time>(progress * _lastDurationMs),
		crl::time(0),
		_lastDurationMs);
	if (_seekPositionMs != positionMs) {
		_seekPositionMs = positionMs;
		refreshTimeTexts();
		updateTimestampLabel();

		// This may destroy PlaybackControls.
		_delegate->playbackControlsSeekProgress(positionMs);
	}
}

void PlaybackControls::handleSeekFinished(float64 progress) {
	if (!_lastDurationMs) return;

	const auto positionMs = std::clamp(
		static_cast<crl::time>(progress * _lastDurationMs),
		crl::time(0),
		_lastDurationMs);
	_seekPositionMs = -1;
	refreshTimeTexts();

	// This may destroy PlaybackControls.
	_delegate->playbackControlsSeekFinished(positionMs);
}

template <typename Callback>
void PlaybackControls::startFading(Callback start) {
	if (!_fadeAnimation->animating()) {
		showChildren();
		_playbackSlider->disablePaint(true);
		_volumeController->disablePaint(true);
		_childrenHidden = false;
	}
	start();
	if (_fadeAnimation->animating()) {
		for (const auto child : children()) {
			if (child->isWidgetType()
				&& child != _playbackSlider
				&& child != _volumeController) {
				static_cast<QWidget*>(child)->hide();
			}
		}
		_childrenHidden = true;
	} else {
		fadeFinished();
	}
	_playbackSlider->disablePaint(false);
	_volumeController->disablePaint(false);
}

void PlaybackControls::showAnimated() {
	startFading([this]() {
		_fadeAnimation->fadeIn(st::mediaviewShowDuration);
	});
}

void PlaybackControls::hideAnimated() {
	startFading([this]() {
		_fadeAnimation->fadeOut(st::mediaviewHideDuration);
	});
}

void PlaybackControls::hideInstantly() {
	_fadeAnimation->hide();
}

void PlaybackControls::fadeFinished() {
	fadeUpdated(_fadeAnimation->visible() ? 1. : 0.);
}

void PlaybackControls::fadeUpdated(float64 opacity) {
	_playbackSlider->setFadeOpacity(opacity);
	_volumeController->setFadeOpacity(opacity);
}

float64 PlaybackControls::speedLookup(bool lastNonDefault) const {
	return _delegate->playbackControlsCurrentSpeed(lastNonDefault);
}

void PlaybackControls::saveSpeed(float64 speed) {
	_speedToggle->setSpeed(speed);
	_delegate->playbackControlsSpeedChanged(speed);
}

void PlaybackControls::saveQuality(Media::VideoQuality quality) {
	_speedToggle->setQuality(quality);
	_delegate->playbackControlsQualityChanged(quality);
}

void PlaybackControls::updateSpeedToggleQuality() {
	const auto qualities = _delegate->playbackControlsQualities();
	if (_qualitiesList != qualities) {
		_qualitiesList = qualities;
		if (_speedController) {
			_speedController->setQualities(qualities);
		}
	}
	_speedToggle->setQuality(_delegate->playbackControlsCurrentQuality());
}

void PlaybackControls::updatePlaybackSpeed(float64 speed) {
	DEBUG_LOG(("Media playback speed: update to %1.").arg(speed));
	saveSpeed(speed);
	if (_speedController) {
		_speedController->reloadFromLookup();
	}
	resizeEvent(nullptr);
}

void PlaybackControls::updatePlaybackVolume(float64 volume) {
	_delegate->playbackControlsVolumeChanged(volume);
	_volumeController->setValue(volume);
	updateVolumeToggleIcon();
}

void PlaybackControls::updatePlayback(const Player::TrackState &state) {
	updatePlayPauseResumeState(state);
	_playbackProgress->updateState(state, countDownloadedTillPercent(state));
	updateTimeTexts(state);
	updateTimestampLabel();
}

void PlaybackControls::updateVolumeToggleIcon() {
	const auto volume = _delegate->playbackControlsCurrentVolume();
	_volumeToggle->setIconOverride([&] {
		return (volume <= 0.)
			? nullptr
			: (volume < 1 / 2.)
			? &_st.volumeIcon1
			: &_st.volumeIcon2;
	}(), [&] {
		return (volume <= 0.)
			? nullptr
			: (volume < 1 / 2.)
			? &_st.volumeIcon1Over
			: &_st.volumeIcon2Over;
	}());
}

float64 PlaybackControls::countDownloadedTillPercent(
		const Player::TrackState &state) const {
	if (_loadingReady > 0 && _loadingReady == _loadingTotal) {
		return 1.;
	}
	const auto header = state.fileHeaderSize;
	if (!header || _loadingReady <= header || _loadingTotal <= header) {
		return 0.;
	}
	return (_loadingReady - header) / float64(_loadingTotal - header);
}

void PlaybackControls::setTimestamps(std::vector<TimestampData> timestamps) {
	_playbackSlider->clearDividers();
	_playbackSlider->setDividerStyle(
		Ui::MediaSlider::DividerStyle::Gaps);
	_timestamps = std::move(timestamps);
	for (const auto &ts : _timestamps) {
		if (ts.position > 0.) {
			_playbackSlider->addDivider(
				ts.position,
				st::mediaviewPlaybackTimestamp);
		}
	}
	const auto hasLabels = ranges::any_of(
		_timestamps,
		[](const auto &ts) { return !ts.label.isEmpty(); });
	if (hasLabels && !_timestampLabel) {
		_timestampLabel.create(
			this,
			_st.timestamp);
		_timestampLabel->show();
		if (!_sideColumn.isEmpty()) {
			resizeSideLayout(); // LiteGram: 竖排布局不显示章节名。
		}
	} else if (!hasLabels) {
		_timestampLabel.destroy();
	}
	_playbackSlider->update();
	_currentTimestampIndex = -1;
	updateTimestampLabel();
}

bool PlaybackControls::hasTimestamps() const {
	return _timestampLabel != nullptr;
}

auto PlaybackControls::nextTimestamp(float64 progress) const
-> std::optional<TimestampData> {
	for (const auto &ts : _timestamps) {
		if (ts.position > progress + kEps) {
			return ts;
		}
	}
	return std::nullopt;
}

auto PlaybackControls::prevTimestamp(float64 progress) const
-> std::optional<TimestampData> {
	for (auto i = int(_timestamps.size()) - 1; i >= 0; --i) {
		if (_timestamps[i].position < progress - kEps) {
			return _timestamps[i];
		}
	}
	return std::nullopt;
}

void PlaybackControls::updateTimestampLabel() {
	if (!_timestampLabel) {
		return;
	}
	const auto progress = _playbackSlider->value();
	auto index = -1;
	for (auto i = int(_timestamps.size()) - 1; i >= 0; --i) {
		if (_timestamps[i].position <= progress) {
			index = i;
			break;
		}
	}
	if (index == _currentTimestampIndex) {
		return;
	}
	const auto previous = _currentTimestampIndex;
	_currentTimestampIndex = index;
	_timestampLabel->setDirection((index > previous) ? 1 : -1);
	auto text = (index >= 0) ? _timestamps[index].label : QString();
	const auto maxWidth = _playbackSlider->width();
	if (maxWidth > 0
		&& _st.timestamp.font->width(text) > maxWidth) {
		text = _st.timestamp.font->elided(text, maxWidth);
	}
	_timestampLabel->setText(text);
	resizeEvent(nullptr);
	refreshFadeCache();
}

void PlaybackControls::setLoadingProgress(int64 ready, int64 total) {
	if (_loadingReady == ready && _loadingTotal == total) {
		return;
	}
	_loadingReady = ready;
	_loadingTotal = total;
	if (_loadingReady != 0 && _loadingReady != _loadingTotal) {
		if (!_downloadProgress) {
			_downloadProgress.create(this, _st.progress);
			_downloadProgress->setVisible(!_fadeAnimation->animating());
			_loadingPercent = -1;
		}
		const auto progress = total ? (ready / float64(total)) : 0.;
		const auto percent = int(base::SafeRound(progress * 100));
		if (_loadingPercent != percent) {
			_loadingPercent = percent;
			_downloadProgress->setText(QString::number(percent) + '%');
			updateDownloadProgressPosition();
			refreshFadeCache();
		}
	} else {
		_downloadProgress.destroy();
	}
}

void PlaybackControls::refreshFadeCache() {
	if (!_fadeAnimation->animating()) {
		return;
	}
	startFading([&] {
		_fadeAnimation->refreshCache();
	});
}

void PlaybackControls::updatePlayPauseResumeState(const Player::TrackState &state) {
	auto showPause = ShowPauseIcon(state.state) || (_seekPositionMs >= 0);
	if (showPause != _showPause) {
		_showPause = showPause;
		_playPauseResume->setIconOverride(
			_showPause ? &_st.pauseIcon : nullptr,
			_showPause ? &_st.pauseIconOver : nullptr);
	}
}

void PlaybackControls::updateTimeTexts(const Player::TrackState &state) {
	qint64 position = 0;

	if (Player::IsStoppedAtEnd(state.state)) {
		position = state.length;
	} else if (!Player::IsStoppedOrStopping(state.state)) {
		position = state.position;
	} else {
		position = 0;
	}
	auto playFrequency = state.frequency;
	auto playAlready = position / playFrequency;
	auto playLeft = (state.length / playFrequency) - playAlready;

	_lastDurationMs = (state.length * crl::time(1000)) / playFrequency;

	_timeAlready = Ui::FormatDurationText(playAlready);
	auto minus = QChar(8722);
	_timeLeft = minus + Ui::FormatDurationText(playLeft);

	if (_seekPositionMs < 0) {
		refreshTimeTexts();
	}
}

void PlaybackControls::refreshTimeTexts() {
	auto alreadyChanged = false, leftChanged = false;
	auto timeAlready = _timeAlready;
	auto timeLeft = _timeLeft;
	if (_seekPositionMs >= 0) {
		auto playAlready = _seekPositionMs / crl::time(1000);
		auto playLeft = (_lastDurationMs / crl::time(1000)) - playAlready;

		timeAlready = Ui::FormatDurationText(playAlready);
		auto minus = QChar(8722);
		timeLeft = minus + Ui::FormatDurationText(playLeft);
	}

	_playedAlready->setText(timeAlready, &alreadyChanged);
	_toPlayLeft->setText(timeLeft, &leftChanged);
	if (alreadyChanged || leftChanged) {
		resizeEvent(nullptr);
		refreshFadeCache();
	}
}

void PlaybackControls::setInFullScreen(bool inFullScreen) {
	if (_inFullScreen != inFullScreen) {
		_inFullScreen = inFullScreen;
		_fullScreenToggle->setIconOverride(
			_inFullScreen ? &_st.fullScreenOutIcon : nullptr,
			_inFullScreen ? &_st.fullScreenOutIconOver : nullptr);
	}
}

void PlaybackControls::resizeEvent(QResizeEvent *e) {
	if (!_sideColumn.isEmpty()) {
		resizeSideLayout();
		return;
	}
	const auto textSkip = st::mediaviewPlayProgressSkip;
	const auto textLeft = st::mediaviewPlayProgressLeft;
	const auto textTop = st::mediaviewPlayProgressTop;
	_playedAlready->moveToLeft(textLeft + textSkip, textTop);
	_toPlayLeft->moveToRight(textLeft + textSkip, textTop);
	const auto remove = 2 * textLeft + 4 * textSkip + _playedAlready->width() + _toPlayLeft->width();
	auto playbackWidth = width() - remove;
	_playbackSlider->resize(playbackWidth, _st.slider.seekSize.height());
	_playbackSlider->moveToLeft(textLeft + 2 * textSkip + _playedAlready->width(), st::mediaviewPlaybackTop);

	if (_timestampLabel) {
		_timestampLabel->resize(
			_playbackSlider->width(),
			_timestampLabel->height());
		_timestampLabel->moveToLeft(
			_playbackSlider->x(),
			st::mediaviewTimestampLabelTop);
	}

	_playPauseResume->moveToLeft(
		(width() - _playPauseResume->width()) / 2,
		st::mediaviewPlayButtonTop);

	auto right = st::mediaviewButtonsRight;
	if (_speedToggle) {
		_speedToggle->moveToRight(right, st::mediaviewButtonsTop);
		right += _speedToggle->width() + st::mediaviewPipButtonSkip;
	}
	_pictureInPicture->moveToRight(right, st::mediaviewButtonsTop);
	right += _pictureInPicture->width() + st::mediaviewFullScreenButtonSkip;
	_fullScreenToggle->moveToRight(right, st::mediaviewButtonsTop);

	updateDownloadProgressPosition();

	auto left = st::mediaviewVolumeToggleLeft;
	_volumeToggle->moveToLeft(left, st::mediaviewVolumeTop);
	left += _volumeToggle->width() + st::mediaviewVolumeSkip;
	_volumeController->resize(
		st::mediaviewVolumeWidth,
		_st.slider.seekSize.height());
	_volumeController->moveToLeft(left, st::mediaviewVolumeTop + (_volumeToggle->height() - _volumeController->height()) / 2);
}

void PlaybackControls::setSideLayout(QRect column, QRect bar) {
	if (_sideColumn == column && _sideBar == bar) {
		return;
	}
	_sideColumn = column;
	_sideBar = bar;
	const auto side = !_sideColumn.isEmpty();
	// LiteGram: 竖排时音量条也竖着放在音量按钮下面。
	_volumeController->setDirection(side
		? Ui::ContinuousSlider::Direction::Vertical
		: Ui::ContinuousSlider::Direction::Horizontal);
	if (side) {
		setMask(QRegion(_sideColumn) + QRegion(_sideBar));
	} else {
		clearMask();
	}
	// LiteGram: 底部细进度条分三段——已播放用主色（样式里的 activeFg），
	// 已缓存未播放用半透明白，未缓存用更暗的底色。缓存进度来自
	// PlaybackProgress 的 availableTill（streaming 的 receivedTill
	// 和本地已下载比例取较大者），经 setValue(value, receivedTill) 传入。
	_playbackSlider->setColorOverrides(side
		? Ui::MediaSlider::ColorOverrides{
			.inactiveFg = QColor(255, 255, 255, 31),
			.receivedTillFg = QColor(255, 255, 255, 115),
		}
		: Ui::MediaSlider::ColorOverrides());
	resizeEvent(nullptr);
	refreshFadeCache();
	update();
}

QSize PlaybackControls::sideColumnSize() const {
	const auto padding = st::extrasViewerSideControlsPadding;
	const auto skip = st::extrasViewerSideControlsSkip;
	auto width = _st.slider.seekSize.width();
	auto height = st::extrasViewerSideVolumeHeight;
	const auto add = [&](const QWidget *widget) {
		width = std::max(width, widget->width());
		height += skip + widget->height();
	};
	add(_playPauseResume.data());
	add(_volumeToggle.data());
	if (_speedToggle) {
		add(_speedToggle.data());
	}
	add(_pictureInPicture.data());
	add(_fullScreenToggle.data());
	return QSize(width + 2 * padding, height + 2 * padding);
}

void PlaybackControls::resizeSideLayout() {
	// LiteGram: 按钮在 _sideColumn 里自上而下竖排，进度条铺满 _sideBar。
	const auto padding = st::extrasViewerSideControlsPadding;
	const auto skip = st::extrasViewerSideControlsSkip;
	const auto centerX = _sideColumn.x() + _sideColumn.width() / 2;
	auto top = _sideColumn.y() + padding;
	const auto place = [&](QWidget *widget) {
		widget->move(centerX - widget->width() / 2, top);
		top += widget->height() + skip;
	};
	place(_playPauseResume.data());
	place(_volumeToggle.data());
	_volumeController->resize(
		_st.slider.seekSize.width(),
		st::extrasViewerSideVolumeHeight);
	place(_volumeController.data());
	if (_speedToggle) {
		place(_speedToggle.data());
	}
	place(_pictureInPicture.data());
	place(_fullScreenToggle.data());

	const auto barPadding = st::extrasViewerSideBarPadding;
	_playbackSlider->resize(
		std::max(_sideBar.width() - 2 * barPadding, 0),
		_st.slider.seekSize.height());
	_playbackSlider->move(
		_sideBar.x() + barPadding,
		_sideBar.y() + (_sideBar.height() - _playbackSlider->height()) / 2);

	// 画面上不叠文字：时间、下载百分比和章节名移到遮罩外，不显示。
	// 不用 hide()，因为淡入淡出结束时 showChildren() 会把它们重新显示。
	const auto away = QPoint(-10000, -10000);
	_playedAlready->move(away);
	_toPlayLeft->move(away);
	if (_downloadProgress) {
		_downloadProgress->move(away);
	}
	if (_timestampLabel) {
		_timestampLabel->move(away);
	}
}

void PlaybackControls::updateDownloadProgressPosition() {
	if (!_downloadProgress) {
		return;
	} else if (!_sideColumn.isEmpty()) {
		// LiteGram: 竖排布局不显示下载百分比。
		_downloadProgress->move(-10000, -10000);
		return;
	}
	const auto left = _playPauseResume->x() + _playPauseResume->width();
	const auto right = _fullScreenToggle->x();
	const auto available = right - left;
	const auto x = left + (available - _downloadProgress->width()) / 2;
	const auto y = _playPauseResume->y() + (_playPauseResume->height() - _downloadProgress->height()) / 2;
	_downloadProgress->move(x, y);
}

void PlaybackControls::paintEvent(QPaintEvent *e) {
	auto p = QPainter(this);

	if (_fadeAnimation->paint(p)) {
		return;
	}
	if (_childrenHidden) {
		showChildren();
		_playbackSlider->setFadeOpacity(1.);
		_volumeController->setFadeOpacity(1.);
		_childrenHidden = false;
	}
	auto hq = PainterHighQualityEnabler(p);
	p.setOpacity(_st.bgOpacity);
	p.setPen(Qt::NoPen);
	if (!_sideColumn.isEmpty()) {
		// LiteGram: 竖排布局画两块半透明深色底：右侧按钮列和底部细进度条。
		p.setBrush(QColor(0, 0, 0));
		p.drawRoundedRect(_sideColumn, _st.radius, _st.radius);
		if (!_sideBar.isEmpty()) {
			const auto radius = _sideBar.height() / 2.;
			p.drawRoundedRect(_sideBar, radius, radius);
		}
		return;
	}
	p.setBrush(_st.bg);
	p.drawRoundedRect(rect(), _st.radius, _st.radius);
}

void PlaybackControls::mousePressEvent(QMouseEvent *e) {
	e->accept(); // Don't pass event to the Media::View::OverlayWidget.
}

bool PlaybackControls::hasMenu() const {
	return _speedController && _speedController->hasMenu();
}

bool PlaybackControls::dragging() const {
	return _volumeController->isChanging()
		|| _playbackSlider->isChanging()
		|| _playPauseResume->isOver()
		|| _volumeToggle->isOver()
		|| (_speedToggle && _speedToggle->isOver())
		|| _fullScreenToggle->isOver()
		|| _pictureInPicture->isOver()
		|| hasMenu();
}

PlaybackControls::~PlaybackControls() = default;

} // namespace View
} // namespace Media
