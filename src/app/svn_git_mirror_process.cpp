#include "app/provider_worker_command.h"
#include "app/svn_failure.h"
#include "app/svn_git_mirror_service.h"
#include "common/utils/diagnostic_log.h"
#include "common/vcs/git_command.h"
#include "common/vcs/svn_environment.h"

#include <string>

namespace uam
{
	namespace
	{
		constexpr int kMirrorCommandTimeoutMs = 10 * 60 * 1000;
	}

	SvnGitMirrorRunner CreateSvnGitMirrorRunner()
	{
		return [](const SvnGitMirrorCommand& command, std::string& output)
		{
			ProviderWorkerInvocation invocation;
			invocation.direct_process = true;
			// Standard output alone: svn's warnings and Git's notes on standard error never reach a parsed reply.
			invocation.structured_stdout = true;
			if (command.git) invocation.argv = uam::vcs::HardenedGitArgv(command.args, uam::vcs::kLocalHostIsWindows);
			else
			{
				invocation.argv = {"svn"};
				invocation.argv.insert(invocation.argv.end(), command.args.begin(), command.args.end());
				invocation.environment_overrides = uam::vcs::SvnEnvironment({});
			}
			invocation.environment_overrides.insert(invocation.environment_overrides.end(), command.environment.begin(), command.environment.end());
			ProcessExecutionResult result = ExecuteProviderWorkerInvocation(invocation, command.directory, kMirrorCommandTimeoutMs);
			output = result.output;
			const bool succeeded = result.ok && result.exit_code == 0 && !result.timed_out && !result.canceled && !result.output_truncated && result.error.empty();
			if (succeeded) return true;
			// The person sees the mirror's own one line; the tool's reason goes only to the diagnostic log, bounded and
			// without the command's paths.
			const std::string operation = command.args.empty() ? std::string("command") : command.args.front() == "--literal-pathspecs" && command.args.size() > 1 ? command.args[1] : command.args.front();
			if (command.git)
			{
				std::string reason = result.diagnostic_tail.empty() ? result.error : result.diagnostic_tail;
				if (const auto end = reason.find('\n'); end != std::string::npos) reason.resize(end);
				if (reason.size() > 300) reason.resize(300);
				uam::diagnostics::Write("SVN mirror: a Git step failed (exit " + std::to_string(result.exit_code) + (result.timed_out ? ", timed out" : "") + "): " + reason);
			}
			else
			{
				ProcessExecutionResult logged = result;
				logged.output = result.diagnostic_tail.empty() ? result.output : result.diagnostic_tail;
				LogSvnFailure(logged, "mirror " + operation);
			}
			return false;
		};
	}
}
