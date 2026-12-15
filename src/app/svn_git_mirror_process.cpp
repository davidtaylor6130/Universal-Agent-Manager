#include "app/provider_worker_command.h"
#include "app/svn_failure.h"
#include "app/svn_git_mirror_service.h"
#include "common/utils/diagnostic_log.h"
#include "common/vcs/git_command.h"
#include "common/vcs/svn_environment.h"

#include <algorithm>
#include <memory>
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
			// A checkout or update has no overall limit, but stops when the caller cancels or it writes nothing for the
			// inactivity limit; other commands stop on the caller's cancel within their time limit.
			std::unique_ptr<SvnGitMirrorActivityWatch> watch;
			if (command.long_running) watch = std::make_unique<SvnGitMirrorActivityWatch>(command.stop, std::chrono::milliseconds(command.inactivity_timeout_ms));
			// Streamed rather than captured, so a large tree's `svn info -R --xml` is not cut at the capture limit.
			output.clear();
			invocation.output_sink = [&output, &watch](std::string_view bytes)
			{
				if (watch) watch->Touch();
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
			const ProcessExecutionResult result = ExecuteProviderWorkerInvocation(invocation, command.directory, command.long_running ? -1 : kMirrorCommandTimeoutMs, watch ? watch->Token() : command.stop);
			if (watch && watch->TimedOut())
				uam::diagnostics::Write("SVN mirror: svn " + (command.args.empty() ? std::string("command") : command.args.front()) + " wrote nothing for " + std::to_string(command.inactivity_timeout_ms / 60000) + " minutes and was stopped.");
			const bool succeeded = result.ok && result.exit_code == 0 && !result.timed_out && !result.canceled && result.error.empty();
			if (succeeded) return true;
			// The mirror matches only svn's error codes in this text and words what the person sees; the tool's reason
			// goes to the diagnostic log, bounded and without the command's paths.
			output = result.diagnostic_tail.empty() ? result.error : result.diagnostic_tail;
			if (command.git)
			{
				// Git's own text carries paths, URLs and branch names (from chat titles): only the step and exit code are logged.
				std::string step;
				for (const std::string& arg : command.args)
					if (!arg.starts_with('-')) { step = arg; break; }
				if (step.size() > 32 || !std::ranges::all_of(step, [](char ch) { return (ch >= 'a' && ch <= 'z') || ch == '-'; })) step = "command";
				uam::diagnostics::Write("SVN mirror: git " + step + " failed (exit " + std::to_string(result.exit_code) + (result.timed_out ? ", timed out" : "") + ").");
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
