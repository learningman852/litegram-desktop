// LiteGram: self-hosted updater for the Windows portable build.
//
// Flow: GET the latest releases of learningman852/litegram-desktop ->
// first release whose tag starts with "litegram-" and that carries
// LiteGram-Desktop-x64.zip (prereleases included) -> compare the sha suffix
// of the tag with LITEGRAM_BUILD_SHA -> confirm box -> download the zip to
// %TEMP%\LiteGramUpdate\<stamp>\ -> write a hidden PowerShell script that
// waits for this process to exit, unpacks the zip and copies it over the exe
// folder (skipping tdata / TelegramForcePortable) -> start it -> Core::Quit().
//
// Nothing here talks to AstraGram or Telegram update servers.
#include "extras/features/litegram_update/litegram_update.h"

#include "boxes/abstract_box.h"
#include "core/application.h"
#include "settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/layers/generic_box.h"
#include "ui/toast/toast.h"
#include "ui/widgets/labels.h"
#include "window/window_controller.h"
#include "styles/style_layers.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QProcess>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>

// LiteGram: CI writes this header next to this file (see litegram.yml,
// "Write LiteGram build sha."); local builds don't have it.
#if __has_include("litegram_build_sha.h")
#include "litegram_build_sha.h"
#endif // __has_include("litegram_build_sha.h")

#ifndef LITEGRAM_BUILD_SHA
#define LITEGRAM_BUILD_SHA ""
#endif // LITEGRAM_BUILD_SHA

namespace LiteGramUpdate {
namespace {

constexpr auto kReleasesApi
	= "https://api.github.com/repos/learningman852/litegram-desktop/releases?per_page=10";
constexpr auto kTagPrefix = "litegram-";
constexpr auto kZipName = "LiteGram-Desktop-x64.zip";
constexpr auto kUserAgent = "LiteGram-Desktop-Updater";
constexpr auto kAutoCheckDelay = 30 * 1000;
constexpr auto kCheckTimeout = 30 * 1000;
constexpr auto kDownloadTimeout = 60 * 1000;

struct Release {
	QString tag;
	QString url;
	qint64 size = 0;
};

struct State {
	QPointer<QNetworkAccessManager> manager;
	QPointer<QNetworkReply> download;
	bool checking = false;
	bool downloading = false;
	bool cancelled = false;
	bool installing = false;
	bool autoScheduled = false;
	rpl::variable<QString> status;
};

State &GetState() {
	static auto result = State();
	return result;
}

QNetworkAccessManager *Manager() {
	auto &state = GetState();
	if (!state.manager) {
		// LiteGram: parented to the app, so it dies before QApplication.
		state.manager = new QNetworkAccessManager(qApp);
	}
	return state.manager.data();
}

QNetworkRequest MakeRequest(const QString &url, int timeout) {
	auto request = QNetworkRequest(QUrl(url));
	request.setHeader(
		QNetworkRequest::UserAgentHeader,
		QString::fromLatin1(kUserAgent));
	request.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::NoLessSafeRedirectPolicy);
	request.setTransferTimeout(timeout);
	return request;
}

[[nodiscard]] bool HasWindow() {
	return Core::IsAppLaunched()
		&& !Core::Quitting()
		&& (Core::App().activePrimaryWindow() != nullptr);
}

void Toast(const QString &text) {
	if (HasWindow()) {
		Ui::Toast::Show(text);
	}
}

void Fail(bool interactive, const QString &text) {
	LOG(("LiteGram Update Error: %1").arg(text));
	GetState().status = text;
	if (interactive) {
		Toast(text);
	}
}

[[nodiscard]] QString ErrorText(not_null<QNetworkReply*> reply, int status) {
	if (status == 403 || status == 429) {
		return u"GitHub 接口访问过于频繁，请稍后再试"_q;
	} else if (reply->error() == QNetworkReply::OperationCanceledError
		|| reply->error() == QNetworkReply::TimeoutError) {
		return u"网络超时，请检查网络后重试"_q;
	} else if (reply->error() != QNetworkReply::NoError) {
		return u"网络错误：%1"_q.arg(reply->errorString());
	}
	return u"服务器返回 HTTP %1"_q.arg(status);
}

[[nodiscard]] std::optional<Release> FindRelease(const QByteArray &bytes) {
	// LiteGram: GitHub does not list releases newest-first reliably,
	// so pick the one with the latest published_at (ISO 8601 strings).
	const auto releases = QJsonDocument::fromJson(bytes).array();
	auto result = std::optional<Release>();
	auto resultPublished = QString();
	for (const auto &value : releases) {
		const auto release = value.toObject();
		if (release.value(u"draft"_q).toBool()) {
			continue;
		}
		const auto tag = release.value(u"tag_name"_q).toString();
		if (!tag.startsWith(QString::fromLatin1(kTagPrefix))) {
			continue;
		}
		const auto published = release.value(u"published_at"_q).toString();
		if (result && published <= resultPublished) {
			continue;
		}
		const auto assets = release.value(u"assets"_q).toArray();
		for (const auto &asset : assets) {
			const auto object = asset.toObject();
			if (object.value(u"name"_q).toString()
				!= QString::fromLatin1(kZipName)) {
				continue;
			}
			const auto url = object.value(
				u"browser_download_url"_q).toString();
			if (url.isEmpty()) {
				continue;
			}
			result = Release{
				.tag = tag,
				.url = url,
				.size = qint64(object.value(u"size"_q).toDouble()),
			};
			resultPublished = published;
			break;
		}
	}
	return result;
}

// LiteGram: "litegram-20261204-caf8068" -> "caf8068".
[[nodiscard]] QString TagSha(const QString &tag) {
	return tag.section('-', -1).trimmed();
}

[[nodiscard]] QString PowerShellQuote(const QString &value) {
	auto copy = value;
	return u"'"_q + copy.replace(u"'"_q, u"''"_q) + u"'"_q;
}

// LiteGram: the updater script. Placeholders are replaced with
// single-quoted PowerShell literals before it is written.
const char kScript[] = R"PS1(
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$appPid = @PID@
$zip = @ZIP@
$work = @WORK@
$target = @TARGET@
$exe = @EXE@
$log = @LOG@
$exeInZip = 'AstraGram.exe'

function Write-Log([string]$message) {
	try {
		$line = '[{0}] {1}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $message
		Add-Content -LiteralPath $log -Value $line -Encoding UTF8
	} catch {}
}

$target = $target.TrimEnd('\')
Write-Log "LiteGram update: $zip -> $target"
try {
	# Wait for LiteGram to exit. No timeout: if quitting was cancelled
	# the update is installed on the next exit.
	try { Wait-Process -Id $appPid -ErrorAction Stop } catch {}
	for ($i = 0; $i -lt 120; $i++) {
		$running = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -and ($_.Path -ieq $exe) })
		if ($running.Count -eq 0) { break }
		Start-Sleep -Milliseconds 500
	}
	Start-Sleep -Seconds 1

	$unpacked = Join-Path $work 'unpacked'
	if (Test-Path -LiteralPath $unpacked) {
		Remove-Item -LiteralPath $unpacked -Recurse -Force
	}
	Expand-Archive -LiteralPath $zip -DestinationPath $unpacked -Force

	# Files sit in the zip root; if the zip holds a single folder, use it.
	$source = $unpacked
	$entries = @(Get-ChildItem -LiteralPath $unpacked -Force)
	if (-not (Test-Path -LiteralPath (Join-Path $unpacked $exeInZip)) -and $entries.Count -eq 1 -and $entries[0].PSIsContainer) {
		$source = $entries[0].FullName
	}
	if (-not (Test-Path -LiteralPath (Join-Path $source $exeInZip))) {
		throw "$exeInZip not found in the update package"
	}

	# Copy over the program folder. tdata and TelegramForcePortable
	# (login data and settings) are never touched.
	& robocopy.exe $source $target /E /XD tdata TelegramForcePortable /R:10 /W:1 /NP /NFL /NDL /NJH /NJS | Out-Null
	if ($LASTEXITCODE -ge 8) {
		throw "robocopy failed with exit code $LASTEXITCODE"
	}
	if ((Split-Path -Leaf $exe) -ine $exeInZip) {
		# The exe was renamed by the user: update it too.
		Copy-Item -LiteralPath (Join-Path $source $exeInZip) -Destination $exe -Force
	}
	Write-Log 'LiteGram update installed.'
} catch {
	Write-Log ('LiteGram update failed: ' + $_.Exception.Message)
} finally {
	try {
		Start-Process -FilePath $exe -WorkingDirectory $target
	} catch {
		Write-Log ('LiteGram restart failed: ' + $_.Exception.Message)
	}
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
)PS1";

void Install(const QString &zipPath) {
	auto &state = GetState();
	const auto work = QFileInfo(zipPath).absolutePath();
	const auto exe = QDir::toNativeSeparators(
		QFileInfo(cExeDir() + cExeName()).absoluteFilePath());
	const auto target = QDir::toNativeSeparators(
		QDir(cExeDir()).absolutePath());
	const auto logPath = QDir::toNativeSeparators(
		QDir(QDir::tempPath()).filePath(u"LiteGramUpdate/update.log"_q));
	const auto scriptPath = QDir(work).filePath(u"litegram_update.ps1"_q);

	auto script = QString::fromUtf8(kScript);
	script.replace(
		u"@PID@"_q,
		QString::number(QCoreApplication::applicationPid()));
	script.replace(
		u"@ZIP@"_q,
		PowerShellQuote(QDir::toNativeSeparators(zipPath)));
	script.replace(
		u"@WORK@"_q,
		PowerShellQuote(QDir::toNativeSeparators(work)));
	script.replace(u"@TARGET@"_q, PowerShellQuote(target));
	script.replace(u"@EXE@"_q, PowerShellQuote(exe));
	script.replace(u"@LOG@"_q, PowerShellQuote(logPath));

	QFile file(scriptPath);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		Fail(true, u"无法写入更新脚本：%1"_q.arg(file.errorString()));
		return;
	}
	// LiteGram: UTF-8 with BOM, so Windows PowerShell 5.1 reads
	// non-ASCII paths correctly.
	file.write("\xEF\xBB\xBF");
	file.write(script.toUtf8());
	file.close();

	QProcess process;
	process.setProgram(u"powershell.exe"_q);
	process.setArguments({
		u"-NoProfile"_q,
		u"-NonInteractive"_q,
		u"-WindowStyle"_q,
		u"Hidden"_q,
		u"-ExecutionPolicy"_q,
		u"Bypass"_q,
		u"-File"_q,
		QDir::toNativeSeparators(scriptPath),
	});
	process.setWorkingDirectory(work);
#ifdef Q_OS_WIN
	process.setCreateProcessArgumentsModifier([](
			QProcess::CreateProcessArguments *args) {
		// LiteGram: no console window at all
		// (drop CREATE_NEW_CONSOLE, add CREATE_NO_WINDOW).
		args->flags &= ~decltype(args->flags)(0x00000010);
		args->flags |= decltype(args->flags)(0x08000000);
	});
#endif // Q_OS_WIN
	auto pid = qint64(0);
	if (!process.startDetached(&pid)) {
		Fail(true, u"无法启动更新程序：%1"_q.arg(process.errorString()));
		return;
	}
	LOG(("LiteGram Update: installer started, pid %1.").arg(pid));
	state.installing = true;
	state.status = u"正在安装更新，程序即将重启…"_q;
	// LiteGram: same exit path as the tray "Quit" action.
	Core::Quit();
}

void ShowProgressBox() {
	if (!HasWindow()) {
		return;
	}
	Ui::show(Box([](not_null<Ui::GenericBox*> box) {
		box->setTitle(rpl::single(u"正在下载更新"_q));
		box->addRow(object_ptr<Ui::FlatLabel>(
			box,
			GetState().status.value(),
			st::boxLabel));
		box->addButton(rpl::single(u"后台下载"_q), [=] {
			box->closeBox();
		});
		box->addLeftButton(rpl::single(u"取消更新"_q), [=] {
			auto &state = GetState();
			if (state.download) {
				state.cancelled = true;
				state.download->abort();
			}
			box->closeBox();
		});
	}), Ui::LayerOption::KeepOther);
}

void Download(const Release &release) {
	auto &state = GetState();
	if (state.downloading || state.installing) {
		return;
	}
	const auto folder = QDir(QDir::tempPath()).filePath(
		u"LiteGramUpdate/"_q
		+ QDateTime::currentDateTime().toString(u"yyyyMMdd-HHmmss-zzz"_q));
	if (!QDir().mkpath(folder)) {
		Fail(true, u"无法创建临时目录：%1"_q.arg(folder));
		return;
	}
	const auto path = QDir(folder).filePath(QString::fromLatin1(kZipName));
	const auto file = std::make_shared<QFile>(path);
	if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		Fail(true, u"无法写入临时文件：%1"_q.arg(file->errorString()));
		return;
	}
	const auto manager = Manager();
	if (!manager) {
		return;
	}
	state.downloading = true;
	state.cancelled = false;
	state.status = u"正在下载更新 %1：0%"_q.arg(release.tag);

	const auto reply = manager->get(
		MakeRequest(release.url, kDownloadTimeout));
	state.download = reply;
	const auto writeFailed = std::make_shared<bool>(false);
	const auto tag = release.tag;
	const auto expected = release.size;

	QObject::connect(reply, &QNetworkReply::readyRead, reply, [=] {
		const auto bytes = reply->readAll();
		if (!*writeFailed && file->write(bytes) != bytes.size()) {
			*writeFailed = true;
			reply->abort();
		}
	});
	QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [=](
			qint64 received,
			qint64 total) {
		if (total <= 0) {
			total = expected;
		}
		const auto percent = (total > 0)
			? int(std::clamp((received * 100) / total, qint64(0), qint64(100)))
			: 0;
		GetState().status = u"正在下载更新 %1：%2%"_q
			.arg(tag)
			.arg(percent);
	});
	QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
		reply->deleteLater();
		auto &current = GetState();
		current.downloading = false;
		current.download = nullptr;
		if (!*writeFailed) {
			const auto rest = reply->readAll();
			if (file->write(rest) != rest.size()) {
				*writeFailed = true;
			}
		}
		file->close();

		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		const auto failed = [&](const QString &text) {
			file->remove();
			QDir(QFileInfo(path).absolutePath()).removeRecursively();
			Fail(true, text);
		};
		if (current.cancelled) {
			current.cancelled = false;
			file->remove();
			QDir(QFileInfo(path).absolutePath()).removeRecursively();
			current.status = u"已取消更新"_q;
			return;
		} else if (*writeFailed) {
			failed(u"下载更新失败：磁盘写入出错"_q);
			return;
		} else if (reply->error() != QNetworkReply::NoError
			|| status != 200) {
			failed(u"下载更新失败："_q + ErrorText(reply, status));
			return;
		}
		const auto size = QFileInfo(path).size();
		if (size <= 0 || (expected > 0 && size != expected)) {
			failed(u"下载更新失败：文件不完整，请重试"_q);
			return;
		}
		QFile check(path);
		if (!check.open(QIODevice::ReadOnly)
			|| check.read(2) != QByteArray("PK")) {
			failed(u"下载更新失败：更新包不是有效的 zip 文件"_q);
			return;
		}
		check.close();
		LOG(("LiteGram Update: downloaded %1 (%2 bytes).").arg(tag).arg(size));
		Install(path);
	});

	ShowProgressBox();
}

void Ask(const Release &release, bool localBuild) {
	if (!HasWindow()) {
		return;
	}
	auto text = u"发现新版本 %1，是否更新？"_q.arg(release.tag);
	if (localBuild) {
		text += u"\n\n当前是本地编译的版本，无法判断是否已是最新。"_q;
	}
	text += u"\n\n更新后程序会自动重启，登录数据和设置会保留。"_q;
	Ui::show(Ui::MakeConfirmBox({
		.text = text,
		.confirmed = [=](Fn<void()> close) {
			close();
			Download(release);
		},
		.confirmText = u"更新"_q,
		.title = u"检查更新"_q,
	}), Ui::LayerOption::KeepOther);
}

void Check(bool interactive) {
	auto &state = GetState();
	if (state.installing) {
		if (interactive) {
			Toast(u"更新已下载，退出程序后会自动安装"_q);
			Core::Quit();
		}
		return;
	} else if (state.downloading) {
		if (interactive) {
			ShowProgressBox();
		}
		return;
	} else if (state.checking) {
		if (interactive) {
			Toast(u"正在检查更新…"_q);
		}
		return;
	}
	const auto manager = Manager();
	if (!manager) {
		return;
	}
	state.checking = true;
	if (interactive) {
		state.status = u"正在检查更新…"_q;
	}
	auto request = MakeRequest(
		QString::fromLatin1(kReleasesApi),
		kCheckTimeout);
	request.setRawHeader("Accept", "application/vnd.github+json");
	const auto reply = manager->get(request);
	QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
		reply->deleteLater();
		auto &current = GetState();
		current.checking = false;
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		const auto bytes = reply->readAll();
		if (reply->error() != QNetworkReply::NoError || status != 200) {
			if (interactive) {
				Fail(true, u"检查更新失败："_q + ErrorText(reply, status));
			} else {
				LOG(("LiteGram Update: silent check failed, HTTP %1, %2."
					).arg(status
					).arg(reply->errorString()));
			}
			return;
		}
		const auto release = FindRelease(bytes);
		if (!release) {
			if (interactive) {
				Fail(true, u"没有找到可用的更新包"_q);
			}
			return;
		}
		const auto local = BuildSha();
		const auto remote = TagSha(release->tag);
		const auto latest = !local.isEmpty()
			&& !remote.isEmpty()
			&& local.startsWith(remote, Qt::CaseInsensitive);
		if (latest) {
			if (interactive) {
				current.status = u"已是最新版本（%1）"_q.arg(release->tag);
				Toast(u"已是最新版本"_q);
			}
			return;
		} else if (local.isEmpty() && !interactive) {
			// LiteGram: local builds don't know their sha, stay quiet.
			return;
		}
		if (interactive) {
			current.status = u"发现新版本 %1"_q.arg(release->tag);
		}
		Ask(*release, local.isEmpty());
	});
}

} // namespace

bool Enabled() {
#ifdef Q_OS_WIN
	return true;
#else // Q_OS_WIN
	return false;
#endif // Q_OS_WIN
}

QString BuildSha() {
	return QString::fromLatin1(LITEGRAM_BUILD_SHA).trimmed();
}

void CheckNow() {
	if (!Enabled()) {
		return;
	}
	Check(true);
}

void ScheduleAutoCheck() {
	auto &state = GetState();
	if (!Enabled() || state.autoScheduled) {
		return;
	}
	state.autoScheduled = true;
	QTimer::singleShot(kAutoCheckDelay, qApp, [] {
		if (!Core::Quitting()) {
			Check(false);
		}
	});
}

rpl::producer<QString> StatusValue() {
	return GetState().status.value();
}

} // namespace LiteGramUpdate
