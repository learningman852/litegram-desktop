// LiteGram: settings page for AI ad detection (Chinese UI strings inline).
#include "extras/ui/settings/settings_ai_ads.h"

#include "lang_auto.h"
#include "extras/features/ai_ads/ai_ads.h"
#include "extras/ui/settings/extras_builder.h"
#include "extras/ui/settings/settings_main.h"
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/layers/generic_box.h"
#include "ui/toast/toast.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

namespace Settings {

using namespace Builder;
using namespace ExtrasBuilder;

namespace {

enum class Field {
	BaseUrl,
	ApiKey,
	Model,
};

QString fieldTitle(Field field) {
	switch (field) {
	case Field::BaseUrl: return u"Base URL"_q;
	case Field::ApiKey: return u"API Key"_q;
	case Field::Model: return u"模型"_q;
	}
	return QString();
}

QString fieldValue(const AiAds::Config &config, Field field) {
	switch (field) {
	case Field::BaseUrl: return config.baseUrl;
	case Field::ApiKey: return config.apiKey;
	case Field::Model: return config.model;
	}
	return QString();
}

QString fieldLabel(Field field) {
	const auto config = AiAds::config();
	const auto value = fieldValue(config, field);
	if (field != Field::ApiKey) {
		return value;
	}
	if (value.isEmpty()) {
		return u"未填写"_q;
	}
	return u"已填写（…%1）"_q.arg(value.right(4));
}

rpl::producer<QString> fieldLabelValue(Field field) {
	return rpl::single(rpl::empty) | rpl::then(
		AiAds::configChanges()
	) | rpl::map([=] {
		return fieldLabel(field);
	});
}

void editFieldBox(not_null<Ui::GenericBox*> box, Field field) {
	box->setTitle(rpl::single(fieldTitle(field)));
	const auto config = AiAds::config();
	const auto input = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		Ui::InputField::Mode::SingleLine,
		rpl::single(fieldTitle(field)),
		fieldValue(config, field)));
	input->selectAll();
	const auto hint = (field == Field::BaseUrl)
		? u"留空则使用默认：%1"_q.arg(AiAds::DefaultBaseUrl(config.provider))
		: (field == Field::Model)
		? u"留空则使用默认：%1"_q.arg(AiAds::DefaultModel(config.provider))
		: u"只保存在本机设置文件里"_q;
	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		rpl::single(hint),
		st::boxLabel));
	box->setFocusCallback([=] {
		input->setFocusFast();
	});
	const auto save = [=] {
		auto updated = AiAds::config();
		const auto text = input->getLastText().trimmed();
		switch (field) {
		case Field::BaseUrl: updated.baseUrl = text; break;
		case Field::ApiKey: updated.apiKey = text; break;
		case Field::Model: updated.model = text; break;
		}
		AiAds::setConfig(updated);
		box->closeBox();
	};
	box->addButton(tr::lng_settings_save(), save);
	box->addButton(tr::lng_cancel(), [=] { box->closeBox(); });
	input->submits() | rpl::on_next(save, box->lifetime());
}

void confirmClear(
		Window::SessionController *controller,
		QString text,
		Fn<void()> action) {
	if (!controller) {
		return;
	}
	controller->show(Ui::MakeConfirmBox({
		.text = text,
		.confirmed = [=](Fn<void()> &&close) {
			action();
			Ui::Toast::Show(u"已清空"_q);
			close();
		},
		.confirmText = u"清空"_q,
		.confirmStyle = &st::attentionBoxButton,
	}));
}

void BuildAiAds(SectionBuilder &builder, ExtrasSectionBuilder &extras) {
	const auto controller = builder.controller();

	builder.addSkip();
	extras.addToggle({
		.id = u"extras/aiAds/enabled"_q,
		.title = rpl::single(u"启用 AI 识别广告"_q),
		.getter = [] { return AiAds::config().enabled; },
		.setter = [](bool value) {
			auto updated = AiAds::config();
			updated.enabled = value;
			AiAds::setConfig(updated);
		},
		.keywords = { u"AI"_q, u"广告"_q, u"ads"_q, u"spam"_q },
	});
	builder.addDividerText(rpl::single(
		u"自动判断群聊和评论区里的消息是不是广告、引流或垃圾推广，命中的消息会像过滤规则一样被隐藏（聊天菜单里「显示已过滤的消息」可以临时查看）。频道自己发的帖子、私聊、自己发的消息和已保存的消息不会被判断。结果按消息缓存在本机，不会重复请求。"_q));

	builder.addSubsectionTitle(rpl::single(u"服务商"_q));
	extras.addChooseButton({
		.id = u"extras/aiAds/provider"_q,
		.title = rpl::single(u"服务商"_q),
		.boxTitle = rpl::single(u"选择服务商"_q),
		.initialSelection = (AiAds::config().provider == AiAds::Provider::OpenAI)
			? 1
			: 0,
		.options = { u"TypeSafe Jev"_q, u"OpenAI 兼容接口"_q },
		.setter = [](int index) {
			auto updated = AiAds::config();
			const auto provider = (index == 1)
				? AiAds::Provider::OpenAI
				: AiAds::Provider::Jev;
			if (updated.provider == provider) {
				return;
			}
			// Like the Python presets: switching resets URL and model.
			updated.provider = provider;
			updated.baseUrl = AiAds::DefaultBaseUrl(provider);
			updated.model = AiAds::DefaultModel(provider);
			AiAds::setConfig(updated);
		},
	});
	for (const auto field : { Field::BaseUrl, Field::ApiKey, Field::Model }) {
		builder.addButton({
			.id = u"extras/aiAds/field%1"_q.arg(int(field)),
			.title = rpl::single(fieldTitle(field)),
			.st = &st::settingsButtonNoIcon,
			.label = fieldLabelValue(field),
			.onClick = [=] {
				if (controller) {
					controller->show(Box(editFieldBox, field));
				}
			},
		});
	}
	builder.addButton({
		.id = u"extras/aiAds/test"_q,
		.title = rpl::single(u"测试连接"_q),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			Ui::Toast::Show(u"正在测试…"_q);
			AiAds::testConnection([](QString error) {
				Ui::Toast::Show(error.isEmpty()
					? u"连接正常，能认出广告"_q
					: QString(u"测试失败："_q + error));
			});
		},
	});
	builder.addDividerText(rpl::single(
		u"默认用 TypeSafe Jev（一次请求批量判断多条消息）；也可以填任意 OpenAI 兼容接口（Base URL + Key + 模型）。"_q));

	builder.addSubsectionTitle(rpl::single(u"处理方式"_q));
	builder.addButton({
		.id = u"extras/aiAds/action"_q,
		.title = rpl::single(u"命中广告时"_q),
		.st = &st::settingsButtonNoIcon,
		// LiteGram: click switches between hide and collapse (one-line
		// placeholder, same as filter rules).
		.label = rpl::single(rpl::empty) | rpl::then(
			AiAds::configChanges()
		) | rpl::map([] {
			return (AiAds::config().action == u"collapse"_q)
				? u"折叠"_q
				: u"隐藏"_q;
		}),
		.onClick = [] {
			auto updated = AiAds::config();
			updated.action = (updated.action == u"collapse"_q)
				? u"hide"_q
				: u"collapse"_q;
			AiAds::setConfig(updated);
		},
	});
	builder.addButton({
		.id = u"extras/aiAds/clearCache"_q,
		.title = rpl::single(u"清空缓存"_q),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty) | rpl::then(
			AiAds::configChanges()
		) | rpl::map([] {
			return QString::number(AiAds::cachedCount());
		}),
		.onClick = [=] {
			confirmClear(
				controller,
				u"清空 AI 的判断结果缓存？之后看到的消息会重新请求判断。你的手动标记不受影响。"_q,
				[] { AiAds::clearCache(); });
		},
	});
	builder.addButton({
		.id = u"extras/aiAds/clearMarks"_q,
		.title = rpl::single(u"清空我的标记"_q),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty) | rpl::then(
			AiAds::configChanges()
		) | rpl::map([] {
			return QString::number(AiAds::marksCount());
		}),
		.onClick = [=] {
			confirmClear(
				controller,
				u"清空你手动标记的「广告 / 不是广告」以及给 AI 学习的样例？"_q,
				[] { AiAds::clearMarks(); });
		},
	});
	builder.addDividerText(rpl::single(
		u"在消息上右键可以「标记为广告」或「标记为不是广告」。手动标记总是优先于 AI 的判断，并且会作为样例（最近约 20 条）随请求发给模型。"_q));
}

const auto kMeta = BuildHelper({
	.id = ExtrasAiAds::Id(),
	.parentId = ExtrasMain::Id(),
	.title = u"AI 识别广告"_q,
	.icon = &st::menuIconBlock,
}, [](SectionBuilder &builder) {
	auto extras = ExtrasSectionBuilder(builder);
	BuildAiAds(builder, extras);
});

} // namespace

rpl::producer<QString> ExtrasAiAds::title() {
	return rpl::single(u"AI 识别广告"_q);
}

ExtrasAiAds::ExtrasAiAds(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Section(parent, controller) {
	setupContent();
}

void ExtrasAiAds::setupContent() {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
	build(content, kMeta.build);
	Ui::ResizeFitChild(this, content);
}

Type ExtrasAiAdsId() {
	return ExtrasAiAds::Id();
}

} // namespace Settings
