#pragma once

#ifdef _DEBUG
#include "extras/debug/debug_commands.h"

#include <QtCore/QStringList>

namespace Main {
class Session;
} // namespace Main

namespace HistoryView::Controls {
class VoiceRecordBar;
} // namespace HistoryView::Controls

namespace ExtrasDebug {

[[nodiscard]] bool canSimulateVoiceRecording(not_null<Main::Session*> session);
[[nodiscard]] bool interceptVoiceRecording(
	not_null<Main::Session*> session,
	not_null<HistoryView::Controls::VoiceRecordBar*> bar);

namespace Commands {

[[nodiscard]] Result simulateVoice(const QStringList &args);

} // namespace Commands
} // namespace ExtrasDebug
#endif
