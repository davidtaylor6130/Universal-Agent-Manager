#include "app/provider_worker_command.h"
#include "app/svn_failure.h"
#include "app/svn_git_mirror_service.h"
#include "common/utils/diagnostic_log.h"
#include "common/vcs/git_command.h"
#include "common/vcs/svn_environment.h"

#include <string>
#include <string_view>

namespace uam
{
	namespace
	{
		/// A read or a single commit; a checkout or update of a large tree has no limit.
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
			// Streamed rather than captured, so a large tree's `svn info -R --xml` is not cut at the capture limit.
			output.clear();
			invocation.output_sink = [&output](std::string_view bytes)
			{
				output.append(bytes);
				return true;
			};
			if (command.git) invocation.argv = uam::vcs::HardenedGitArgv(command.args, uam::vcs::kLocalHostIsWindows);
			else
			{
				invocation.argv = {"svn"};
				invocation.argv.insert(invocation.argv.end(), command.args.begin(), command.args.end());
				invocation.environment_overrides = uam::vcs::SvnEnvironment({});
			}
			invocation.environment_overrides.insert(invocation.environment_overrides.end(), command.environment.begin(), command.environment.end());
			const ProcessExecutionResult result = ExecuteProviderWorkerInvocation(invocation, command.directory, command.long_running ? -1 : kMirrorCommandTimeoutMs);
			const bool succeeded = result.ok && result.exit_code == 0 && !result.timed_out && !result.canceled && result.error.empty();
			if (succeeded) return true;
			// The mirror matches only svn's error codes in this text and words what the person sees; the tool's reason
			// goes to the diagnostic log, bounded and without the command's paths.
			output = result.diagnostic_tail.empty() ? result.error : result.diagnostic_tail;
			if (command.git)
			{
				std::string reason = output;
				if (const auto end = reason.find('\n'); end != std::string::npos) reason.resize(end);
				if (reason.size() > 300) reason.resize(300);
				uam::diagnostics::Write("SVN mirror: a Git step failed (exit " + std::to_string(result.exit_code) + (result.timed_out ? ", timed out" : "") + "): " + reason);
			}
			else
			{
				ProcessExecutionResult logged = result;
				logged.output = output;
				LogSvnFailure(logged, "mirror " + (command.args.empty() ? std::string("command") : command.args.front()));
			}
			return false;
		};
	}
}
