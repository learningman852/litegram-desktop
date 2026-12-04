#include "extras/ui/settings/settings_filters.h"

#include "lang_auto.h"
#include "extras/extras_settings.h"
#include "extras/data/extras_database.h"
#include "extras/features/filters/filters_cache_controller.h"
#include "extras/ui/boxes/import_filters_box.h"
#include "extras/ui/settings/extras_builder.h"
#include "extras/ui/settings/settings_main.h"
#include "extras/utils/telegram_helpers.h"
#include "boxes/abstract_box.h"
#include "boxes/peer_list_box.h"
#include "core/application.h"
#include "filters/per_dialog_filter.h"
#include "filters/settings_filters_list.h"
#include "inline_bots/bot_attach_web_view.h"
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "settings/settings_card_layout.h"
#include "styles/style_extras_icons.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "ui/vertical_list.h"
#include "ui/boxes/confirm_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h" // LiteGram
#include "ui/widgets/fields/input_field.h" // LiteGram
#include "ui/widgets/labels.h" // LiteGram
#include "ui/widgets/popup_menu.h" // LiteGram
#include "ui/wrap/padding_wrap.h" // LiteGram: FixedHeightWidget
#include "ui/qt_object_factory.h" // LiteGram
#include "base/timer.h" // LiteGram
#include "styles/style_connection_box.h" // LiteGram: proxyFormInput
#include "unicode/regex.h" // LiteGram

#include <QUuid>
#include <memory>
#include "ui/widgets/menu/menu_add_action_callback.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_controller.h"
#include "window/window_peer_menu.h"
#include "window/window_session_controller.h"

namespace Settings {

using namespace Builder;
using namespace ExtrasBuilder;

namespace {

// LiteGram: inline Chinese strings (no lang pack entries).
[[nodiscard]] QString TitleText() { return u"\u6D88\u606F\u8FC7\u6EE4"_q; }
[[nodiscard]] QString AboutText() {
	return u"\u9891\u9053\u91CC\u7684\u300C\u5E7F\u544A\u300D\u8D5E\u52A9\u6D88\u606F\u6C38\u8FDC\u4E0D\u4F1A\u51FA\u73B0\uFF1B\u8FD9\u91CC\u518D\u6309\u5173\u952E\u8BCD\u6216\u6B63\u5219\u5C4F\u853D\u7FA4\u804A\u548C\u9891\u9053\u7684\u6D88\u606F\u3002\u300C\u9690\u85CF\u300D\u662F\u76F4\u63A5\u770B\u4E0D\u89C1\uFF0C\u300C\u6298\u53E0\u300D\u662F\u7559\u4E00\u884C\uFF0C\u70B9\u4E00\u4E0B\u5C55\u5F00\u3002\u53F3\u952E\u4E5F\u80FD\u4E00\u952E\u52A0\u8BCD\u3002"_q;
}
[[nodiscard]] QString ModeText(bool collapse) {
	return collapse ? u"\u6298\u53E0 \u25BE"_q : u"\u9690\u85CF \u25BE"_q;
}

void RefreshFilters() {
	FiltersCacheController::rebuildCache();
	FiltersCacheController::fireUpdate();
}

[[nodiscard]] bool IsValidRegex(const QString &text) {
	auto status = U_ZERO_ERROR;
	const auto utf8 = text.toStdString();
	const auto pattern = std::unique_ptr<icu::RegexPattern>(
		icu::RegexPattern::compile(
			icu::UnicodeString::fromUTF8(utf8),
			0,
			status));
	return pattern && !U_FAILURE(status);
}

// LiteGram: grey subtitle under a toggle row, like the Python version.
void AddToggleSubtitle(
		not_null<Ui::SettingsButton*> button,
		const QString &text) {
	button->setProperty(
		"settingsRightLabelSkip",
		button->st().toggleSkip + style::ConvertScale(56));
	const auto label = Ui::CreateChild<Ui::FlatLabel>(
		button.get(),
		rpl::single(text),
		st::settingsCardRowDescription);
	label->setObjectName(u"settings.row.description"_q);
	label->setAttribute(Qt::WA_TransparentForMouseEvents);
	label->show();
	rpl::combine(
		button->sizeValue(),
		label->sizeValue()
	) | rpl::on_next([=] {
		LayoutSectionRow(button);
	}, label->lifetime());
}

// LiteGram: one editable rule row:
// [keyword / regex field] [x] 正则  [折叠 ▾]  删除
void AddRuleRow(
		not_null<Ui::VerticalLayout*> rows,
		const RegexFilter &initial,
		bool focus,
		Fn<void()> scheduleRefresh) {
	const auto &fieldSt = st::proxyFormInput;
	const auto skip = style::ConvertScale(6);
	const auto row = rows->add(
		object_ptr<Ui::FixedHeightWidget>(rows, fieldSt.heightMin),
		style::margins(
			st::settingsButtonNoIcon.padding.left(),
			skip,
			st::settingsButtonNoIcon.padding.right(),
			skip));
	const auto state = row->lifetime().make_state<RegexFilter>(initial);

	const auto field = Ui::CreateChild<Ui::InputField>(
		row,
		fieldSt,
		Ui::InputField::Mode::SingleLine,
		rpl::single(u"\u5173\u952E\u8BCD\u6216\u6B63\u5219"_q),
		QString::fromStdString(state->text));
	const auto regex = Ui::CreateChild<Ui::Checkbox>(
		row,
		u"\u6B63\u5219"_q,
		state->regex,
		st::defaultCheckbox);
	const auto mode = Ui::CreateChild<Ui::LinkButton>(
		row,
		ModeText(state->collapse),
		st::defaultLinkButton);
	const auto remove = Ui::CreateChild<Ui::LinkButton>(
		row,
		u"\u5220\u9664"_q,
		st::defaultLinkButton);
	field->show();
	regex->show();
	mode->show();
	remove->show();

	const auto save = [=] {
		Database::addRegexFilter(*state);
		scheduleRefresh();
	};
	const auto validate = [=] {
		const auto text = QString::fromStdString(state->text);
		if (state->regex && !text.isEmpty() && !IsValidRegex(text)) {
			field->showErrorNoFocus();
		}
	};

	field->changes() | rpl::on_next([=] {
		state->text = field->getLastText().toStdString();
		save();
	}, field->lifetime());
	field->focusedChanges() | rpl::filter([](bool focused) {
		return !focused;
	}) | rpl::on_next([=] {
		validate();
	}, field->lifetime());

	regex->checkedChanges() | rpl::on_next([=](bool checked) {
		state->regex = checked;
		save();
		validate();
	}, regex->lifetime());

	mode->setClickedCallback([=] {
		const auto menu = Ui::CreateChild<Ui::PopupMenu>(
			row,
			st::popupMenuWithIcons);
		menu->setAttribute(Qt::WA_DeleteOnClose);
		const auto choose = [=](bool collapse) {
			state->collapse = collapse;
			mode->setText(ModeText(collapse));
			save();
		};
		menu->addAction(u"\u6298\u53E0"_q, [=] { choose(true); });
		menu->addAction(u"\u9690\u85CF"_q, [=] { choose(false); });
		menu->popup(QCursor::pos());
	});

	remove->setClickedCallback([=] {
		const auto id = state->id;
		Database::deleteExclusionsByFilterId(id);
		Database::deleteFilter(id);
		scheduleRefresh();
		crl::on_main(rows.get(), [=] {
			delete row;
		});
	});

	row->widthValue() | rpl::on_next([=](int width) {
		const auto height = row->height();
		const auto gap = style::ConvertScale(12);
		auto right = width;
		remove->moveToLeft(
			right - remove->width(),
			(height - remove->height()) / 2);
		right -= remove->width() + gap;
		mode->moveToLeft(
			right - mode->width(),
			(height - mode->height()) / 2);
		right -= mode->width() + gap;
		regex->moveToLeft(
			right - regex->width(),
			(height - regex->height()) / 2);
		right -= regex->width() + gap;
		field->resizeToWidth(std::max(right, style::ConvertScale(80)));
		field->moveToLeft(0, (height - field->height()) / 2);
	}, row->lifetime());

	if (focus) {
		crl::on_main(field, [=] {
			field->setFocusFast();
		});
	}
}

void BuildRulesCard(SectionBuilder &builder) {
	builder.addPageContent([](const WidgetContext &wctx) {
		const auto card = AddCardGroup(wctx.container);
		const auto rows = card->add(object_ptr<Ui::VerticalLayout>(card));

		// Rebuilding the cache re-lays out every open chat, so typing in
		// a rule is batched; the page's teardown flushes the last change.
		const auto dirty = std::make_shared<bool>(false);
		const auto timer = rows->lifetime().make_state<base::Timer>([=] {
			*dirty = false;
			RefreshFilters();
		});
		rows->lifetime().add([=] {
			if (*dirty) {
				RefreshFilters();
			}
		});
		const auto scheduleRefresh = [=] {
			*dirty = true;
			timer->callOnce(400);
		};

		for (const auto &filter : Database::getShared()) {
			AddRuleRow(rows, filter, false, scheduleRefresh);
		}

		const auto add = card->add(CreateButtonWithIcon(
			card,
			rpl::single(u"\u6DFB\u52A0"_q),
			st::settingsButtonNoIcon,
			{}));
		add->addClickHandler([=] {
			// LiteGram: new rules are shared (all groups and channels),
			// plain keyword, folded by default.
			auto filter = RegexFilter();
			const auto uuid = QUuid::createUuid().toRfc4122();
			filter.id.assign(uuid.begin(), uuid.end());
			filter.text = std::string();
			filter.enabled = true;
			filter.reversed = false;
			filter.caseInsensitive = true;
			filter.dialogId = std::nullopt;
			filter.collapse = true;
			filter.regex = false;
			Database::addRegexFilter(filter);
			AddRuleRow(rows, filter, true, scheduleRefresh);
		});
	});
}

void BuildFiltersSettings(SectionBuilder &builder) {
	auto *settings = &ExtrasSettings::getInstance();

	builder.addSkip();
	builder.addSubsectionTitle(rpl::single(TitleText()));
	builder.addDividerText(rpl::single(AboutText()));

	const auto enabledButton = builder.addButton({
		.id = u"extras/filtersEnabled"_q,
		.title = rpl::single(u"\u542F\u7528\u5173\u952E\u8BCD\u8FC7\u6EE4"_q),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(settings->filtersEnabled()),
		.keywords = { u"filter"_q },
	});
	if (enabledButton) {
		AddToggleSubtitle(enabledButton, u"\u5173\u6389\u540E\u6240\u6709\u6D88\u606F\u7167\u5E38\u663E\u793A"_q);
		enabledButton->toggledValue(
		) | rpl::filter([=](bool enabled) {
			return (enabled != settings->filtersEnabled());
		}) | on_next([=](bool enabled) {
			auto &instance = ExtrasSettings::getInstance();
			instance.setFiltersEnabled(enabled);
			// LiteGram: shared rules always apply in groups too.
			if (enabled) {
				instance.setFiltersEnabledInChats(true);
			}
			RefreshFilters();
		}, enabledButton->lifetime());
	}

	const auto blockedButton = builder.addButton({
		.id = u"extras/hideFromBlocked"_q,
		.title = rpl::single(u"\u9690\u85CF\u5DF2\u5C4F\u853D\u7684\u4EBA"_q),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(settings->hideFromBlocked()),
	});
	if (blockedButton) {
		AddToggleSubtitle(
			blockedButton,
			u"\u88AB\u4F60\u5C4F\u853D\u7684\u4EBA\u5728\u7FA4\u91CC\u53D1\u7684\u6D88\u606F\u5B8C\u5168\u4E0D\u663E\u793A"_q);
		blockedButton->toggledValue(
		) | rpl::filter([=](bool enabled) {
			return (enabled != settings->hideFromBlocked());
		}) | on_next([=](bool enabled) {
			ExtrasSettings::getInstance().setHideFromBlocked(enabled);
			RefreshFilters();
		}, blockedButton->lifetime());
	}

	BuildRulesCard(builder);
	builder.addSkip();
}

void BuildShared(SectionBuilder &builder) {
	builder.addDivider();
	builder.addSkip();
	// LiteGram: the original AstraGram lists live under "更多".
	builder.addSubsectionTitle(rpl::single(u"\u66F4\u591A"_q));

	const auto controller = builder.controller();
	builder.addButton({
		.id = u"extras/sharedFilters"_q,
		.title = tr::extras_RegexFiltersShared(),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			controller->dialogId = std::nullopt;
			controller->showExclude = false;
			controller->showSettings(ExtrasFiltersList::Id());
		},
	});
}

void BuildShadowBan(SectionBuilder &builder) {
	const auto controller = builder.controller();

	builder.addButton({
		.id = u"extras/shadowBanIds"_q,
		.altIds = { u"extras/shadowBanList"_q },
		.title = tr::extras_FiltersShadowBan(),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			controller->dialogId = std::nullopt;
			controller->showExclude = false;
			controller->shadowBan = true;
			controller->showSettings(ExtrasFiltersList::Id());
		},
	});
}

void BuildPerDialog(SectionBuilder &builder) {
	builder.addPageContent([](const WidgetContext &wctx) {
		if (!Database::hasPerDialogFilters()) {
			return;
		}

		const auto container = AddCardGroup(wctx.container);
		const auto controller = wctx.controller;


		auto ctrl = container->lifetime().make_state<PerDialogFiltersListController>(
			&controller->session(),
			controller);

		auto list = object_ptr<Ui::PaddingWrap<PeerListContent>>(
			container,
			object_ptr<PeerListContent>(
				container,
				ctrl),
			QMargins(0, -st::peerListBox.padding.top(), 0, -st::peerListBox.padding.bottom()));
		const auto content = container->add(std::move(list));
		auto delegate = container->lifetime().make_state<PeerListContentDelegateSimple>();
		delegate->setContent(content->entity());
		ctrl->setDelegate(delegate);
	});
}

const auto kMeta = BuildHelper({
	.id = ExtrasFilters::Id(),
	.parentId = ExtrasMain::Id(),
	.title = &tr::extras_CategoryFilters,
	.icon = &st::menuIconTagFilter,
}, [](SectionBuilder &builder) {
	if (!ExtrasSettings::getInstance().devFeaturesEnabled()) {
		return;
	}
	BuildFiltersSettings(builder);
	BuildShared(builder);
	BuildShadowBan(builder);
	BuildPerDialog(builder);
});

} // namespace

rpl::producer<QString> ExtrasFilters::title() {
	return tr::extras_CategoryFilters();
}

void ExtrasFilters::fillTopBarMenu(const Ui::Menu::MenuCallback &addAction) {
	addAction(
		tr::extras_FiltersMenuSelectChat(tr::now),
		[=] {
			const auto window = Core::App().activeWindow();
			const auto controller = window
				? window->sessionController()
				: nullptr;
			if (!controller) {
				return;
			}
			auto types = InlineBots::PeerTypes();
			types |= InlineBots::PeerType::Bot;
			types |= InlineBots::PeerType::Group;
			types |= InlineBots::PeerType::Broadcast;

			Window::ShowChooseRecipientBox(
				controller,
				[=](not_null<Data::Thread*> thread) {
					const auto peer = thread->peer();
					controller->dialogId = getDialogIdFromPeer(peer);
					controller->showExclude = true;
					controller->showSettings(ExtrasFiltersList::Id());
					return true;
				},
				tr::extras_FiltersMenuSelectChat(),
				nullptr,
				types);
		},
		&st::menuIconSearch);
	addAction({ .isSeparator = true });
	addAction(
		tr::extras_FiltersMenuImport(tr::now),
		[=] {
			auto box = Box(Ui::FillImportFiltersBox, true);
			Ui::show(std::move(box));
		},
		&st::menuIconArchive);
	if (Database::hasFilters()) {
		addAction(
			tr::extras_FiltersMenuExport(tr::now),
			[=] {
				auto box = Box(Ui::FillImportFiltersBox, false);
				Ui::show(std::move(box));
			},
			&st::menuIconUnarchive);
	}
	addAction({ .isSeparator = true });
	addAction({
		.text = tr::extras_FiltersMenuClear(tr::now),
		.handler = [=] {
			auto callback = [=](Fn<void()> &&close) {
				Database::deleteAllFilters();
				Database::deleteAllExclusions();
				FiltersCacheController::rebuildCache();
				FiltersCacheController::fireUpdate();
				close();
			};
			auto box = Ui::MakeConfirmBox({
				.text = tr::extras_FiltersClearPopupText(),
				.confirmed = callback,
				.confirmText = tr::extras_FiltersClearPopupActionText(),
				.confirmStyle = &st::attentionBoxButton,
			});
			Ui::show(std::move(box));
		},
		.icon = &st::menuIconClearAttention,
		.isAttention = true,
	});
}

ExtrasFilters::ExtrasFilters(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Section(parent, controller) {
	setupContent();
}

void ExtrasFilters::setupContent() {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
	build(content, kMeta.build);
	Ui::ResizeFitChild(this, content);
}

Type ExtrasFiltersId() {
	return ExtrasFilters::Id();
}

} // namespace Settings
