#include "app/svn_branch_service.h"
#include "app/vcs_commit_service.h"

#include <filesystem>
#include <system_error>

namespace uam
{
	SvnBranchRunner CreateSvnBranchRunner(std::stop_token stop)
	{
		return [stop](const std::vector<std::string>& args, const int timeout_ms, std::string& output, std::string& failure)
		{
			// Every target is absolute or a URL, so the directory only has to exist; RunSvn adds the shared SVN environment.
			std::error_code error;
			std::filesystem::path directory = std::filesystem::temp_directory_path(error);
			if (error) directory = std::filesystem::current_path(error);
			// Stopping the copy commit or the switch midway would leave an unconfirmed commit or a locked, half-switched working
			// copy (SvnCommandChangesRepository); only the reads stop, and a stop that came first means it never starts.
			const bool changes_repository = SvnCommandChangesRepository(args);
			if (changes_repository && stop.stop_requested())
			{
				output.clear();
				failure = "Canceled.";
				return false;
			}
			const bool svnversion = !args.empty() && args.front() == "svnversion";
			const ProcessExecutionResult result = svnversion ? RunSvnVersion(directory, {args.begin() + 1, args.end()}, timeout_ms, stop)
			    : RunSvn(directory, args, timeout_ms, changes_repository ? std::stop_token{} : stop);
			output = result.output;
			const bool succeeded = result.ok && result.exit_code == 0 && !result.timed_out && !result.canceled && !result.output_truncated && result.error.empty();
			if (succeeded) failure.clear();
			else
			{
				failure = SvnFailureMessage(result, {});
				// Without svnversion the service reads the same from svn itself, so that is no failure to report.
				if (!svnversion) LogSvnFailure(result, args.empty() ? "command" : args.front());
			}
			return succeeded;
		};
	}
}
