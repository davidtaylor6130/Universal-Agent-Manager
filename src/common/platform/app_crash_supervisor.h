#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uam::platform
{
	/// Reserved for a supervised GUI's explicit restart after normal shutdown.
	inline constexpr int kApplicationRestartExitCode = 75;
	inline constexpr int kDataFolderRestartExitCode = 76;

	/// On every start after the first, so a one-time launch request on the original command line is not carried out again.
	inline constexpr std::string_view kSupervisorRestartArgument = "--uam-restarted";

	/// Accept one restart request only in a GUI child attached to its supervisor.
	/// Returns false in service/subprocess/unsupervised contexts or after acceptance.
	bool RequestApplicationRestart(bool data_folder_transition = false);
	bool ApplicationRestartRequested();
	bool DataFolderRestartRequested();
	bool ConfirmedDataFolderRestart();
	void ConfirmDataFolderShutdown(bool confirmed);
	int RequestedRestartExitCode();

	/// Run the GUI in a child process so fatal crashes can be recovered outside it.
	/// CEF children and service invocations bypass this entry point in main.
	std::optional<int> RunAppCrashSupervisor(const std::vector<std::string>& arguments);
}
