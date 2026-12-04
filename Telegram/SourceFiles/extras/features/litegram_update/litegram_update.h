// LiteGram: self-hosted updater for the Windows portable build.
//
// Replaces the tdesktop / AstraGram updater: checks
// github.com/learningman852/litegram-desktop releases, downloads
// LiteGram-Desktop-x64.zip and swaps the files next to the exe with a hidden
// PowerShell script, never touching tdata / TelegramForcePortable.
#pragma once

namespace LiteGramUpdate {

// LiteGram: true on Windows, where the original updater is fully bypassed.
[[nodiscard]] bool Enabled();

// LiteGram: commit sha the build was made from ("" for local builds).
[[nodiscard]] QString BuildSha();

// LiteGram: manual check from Settings, reports every result.
void CheckNow();

// LiteGram: one silent check ~30 seconds after launch (once per process).
void ScheduleAutoCheck();

// LiteGram: status line for Settings ("" means show the version text).
[[nodiscard]] rpl::producer<QString> StatusValue();

} // namespace LiteGramUpdate
