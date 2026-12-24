#include "test_harness.h"
#include "app/execution_routing_service.h"
#include "app/host_admission_integration.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/runtime/acp/compute_pool_gate.h"
#include "common/runtime/terminal/terminal_launch.h"
#include "common/config/provider_availability.h"

#include <atomic>
#include <barrier>
#include <sstream>
#include <thread>

using namespace uam_test;

namespace
{
	uam::ExecutionRoutingCandidate RoutingHost(const std::string& id, std::size_t slots = 1)
	{
		uam::ExecutionRoutingCandidate candidate;
		candidate.host_id = id;
		candidate.connection_identity = "connection-" + id;
		candidate.confirmed_connection_identity = candidate.connection_identity;
		candidate.provider_configuration_identity = "provider-config";
		candidate.confirmed_provider_configuration_identity = candidate.provider_configuration_identity;
		candidate.pool_enabled = true;
		candidate.provider_confirmed = true;
		candidate.runner_ready = true;
		candidate.runner_compatible = true;
		candidate.provider_supported = true;
		candidate.max_active_turns = slots;
		candidate.mappings.push_back({"local:/repo", "folder-" + id, "/mapped/repo"});
		return candidate;
	}

	uam::ExecutionRoutingRequest RoutingRequest(const std::string& chat_id)
	{
		uam::ExecutionRoutingRequest request;
		request.chat_id = chat_id;
		request.automatic_enabled = true;
		request.source_workspace_identity = "local:/repo";
		return request;
	}
}

UAM_TEST(ExecutionRoutingUsesLeastOccupiedEligibleHostAndStableTieBreak)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> hosts{RoutingHost("z", 3), RoutingHost("a", 3)};
	const uam::ExecutionRoutingDecision tie = service.Admit(RoutingRequest("first"), hosts, {});
	UAM_ASSERT_EQ(tie.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(tie.assignment.host_id, std::string("a"));
	const uam::ExecutionRoutingDecision next = service.Admit(RoutingRequest("second"), hosts, {{"first", "a"}, {"first", "a"}});
	UAM_ASSERT_EQ(next.assignment.host_id, std::string("z"));
	UAM_ASSERT_EQ(next.assignment.destination_folder_id, std::string("folder-z"));
}

UAM_TEST(ExecutionRoutingRequiresConfirmedCurrentCapabilityAndExactWorkspace)
{
	const uam::ExecutionRoutingCandidate ready = RoutingHost("remote");
	for (int invalidation = 0; invalidation < 8; ++invalidation)
	{
		uam::ExecutionRoutingService service;
		uam::ExecutionRoutingCandidate candidate = ready;
		switch (invalidation)
		{
		case 0: candidate.pool_enabled = false; break;
		case 1: candidate.provider_confirmed = false; break;
		case 2: candidate.runner_ready = false; break;
		case 3: candidate.runner_compatible = false; break;
		case 4: candidate.provider_supported = false; break;
		case 5: candidate.confirmed_connection_identity = "stale"; break;
		case 6: candidate.confirmed_provider_configuration_identity = "stale"; break;
		case 7: candidate.max_active_turns = 0; break;
		}
		UAM_ASSERT_EQ(service.Admit(RoutingRequest("candidate"), {candidate}, {}).status, uam::ExecutionRoutingStatus::Waiting);
	}
	uam::ExecutionRoutingService service;
	uam::ExecutionRoutingRequest request = RoutingRequest("worktree");
	request.source_workspace_identity = "local:/repo/worktrees/branch";
	UAM_ASSERT_EQ(service.Admit(request, {ready}, {}).status, uam::ExecutionRoutingStatus::Waiting);
	request.automatic_enabled = false;
	UAM_ASSERT_EQ(service.Admit(request, {ready}, {}).status, uam::ExecutionRoutingStatus::Disabled);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("no-local-fallback"), {RoutingHost("local")}, {}).status, uam::ExecutionRoutingStatus::Waiting);
}

UAM_TEST(ExecutionRoutingConcurrentAdmissionsReserveOneSlotAtomically)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> hosts{RoutingHost("remote")};
	std::barrier gate(3);
	uam::ExecutionRoutingDecision first;
	uam::ExecutionRoutingDecision second;
	std::jthread first_thread([&] { gate.arrive_and_wait(); first = service.Admit(RoutingRequest("first"), hosts, {}); });
	std::jthread second_thread([&] { gate.arrive_and_wait(); second = service.Admit(RoutingRequest("second"), hosts, {}); });
	gate.arrive_and_wait();
	first_thread.join();
	second_thread.join();
	const int admitted = static_cast<int>(first.status == uam::ExecutionRoutingStatus::Assigned) +
	    static_cast<int>(second.status == uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(admitted, 1);
}

UAM_TEST(ExecutionRoutingConcurrentTwoHostOwnersStayPinnedThroughRestartAndRelease)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> hosts{RoutingHost("linux"), RoutingHost("windows")};
	std::barrier gate(4);
	std::vector<uam::ExecutionRoutingDecision> decisions(3);
	std::vector<std::jthread> threads;
	for (std::size_t index = 0; index < decisions.size(); ++index)
	{
		threads.emplace_back([&, index]
		{
			gate.arrive_and_wait();
			decisions[index] = service.Admit(RoutingRequest("chat-" + std::to_string(index)), hosts, {});
		});
	}
	gate.arrive_and_wait();
	for (std::jthread& thread : threads) thread.join();
	std::vector<uam::ExecutionRoutingAssignment> owners;
	std::string waiting_id;
	for (std::size_t index = 0; index < decisions.size(); ++index)
	{
		if (decisions[index].status == uam::ExecutionRoutingStatus::Assigned)
			owners.push_back(decisions[index].assignment);
		else
		{
			UAM_ASSERT_EQ(decisions[index].status, uam::ExecutionRoutingStatus::Waiting);
			UAM_ASSERT(decisions[index].assignment.host_id.empty());
			waiting_id = "chat-" + std::to_string(index);
		}
	}
	UAM_ASSERT_EQ(owners.size(), std::size_t(2));
	UAM_ASSERT(owners[0].host_id != owners[1].host_id);
	UAM_ASSERT(!waiting_id.empty());
	uam::ExecutionRoutingService restored;
	UAM_ASSERT(restored.RestoreReservations(owners));
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest(waiting_id), hosts, {}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(!restored.Release(owners[0].chat_id, false));
	UAM_ASSERT(restored.Release(owners[1].chat_id, true));
	std::vector<uam::ExecutionRoutingCandidate> unavailable = hosts;
	for (uam::ExecutionRoutingCandidate& host : unavailable)
	{
		if (host.host_id == owners[0].host_id) host.runner_ready = false;
	}
	const uam::ExecutionRoutingDecision pinned = restored.Admit(RoutingRequest(owners[0].chat_id), unavailable, {});
	UAM_ASSERT_EQ(pinned.reason, uam::ExecutionRoutingReason::HostUnavailable);
	UAM_ASSERT_EQ(pinned.assignment, owners[0]);
	const uam::ExecutionRoutingDecision released = restored.Admit(RoutingRequest(waiting_id), unavailable, {});
	UAM_ASSERT_EQ(released.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(released.assignment.host_id, owners[1].host_id);
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest(owners[0].chat_id), hosts, {}).assignment, owners[0]);
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest("still-full"), hosts, {}).status, uam::ExecutionRoutingStatus::Waiting);
}

UAM_TEST(ExecutionRoutingExplicitOverrideBypassesAutoSlotsButConsumesOccupancy)
{
	uam::ExecutionRoutingService service;
	uam::ExecutionRoutingCandidate host = RoutingHost("remote");
	host.provider_confirmed = false;
	uam::ExecutionRoutingRequest explicit_request = RoutingRequest("explicit");
	explicit_request.automatic_enabled = false;
	explicit_request.explicit_host_id = "remote";
	explicit_request.explicit_folder_id = "original-folder";
	explicit_request.explicit_directory = "/original/cwd";
	const uam::ExecutionRoutingDecision explicit_result = service.Admit(explicit_request, {host}, {{"busy-chat", "remote"}});
	UAM_ASSERT_EQ(explicit_result.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(explicit_result.assignment.destination_directory, std::string("/original/cwd"));
	host.provider_confirmed = true;
	host.max_active_turns = 2;
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("automatic"), {host}, {{"busy-chat", "remote"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(!service.Release("explicit", false));
	UAM_ASSERT(service.Release("explicit", true));
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("automatic"), {host}, {{"busy-chat", "remote"}}).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingRestartPreservesUncertainOwnerAndOriginalDestination)
{
	uam::ExecutionRoutingService original;
	const uam::ExecutionRoutingDecision assigned = original.Admit(RoutingRequest("accepted"), {RoutingHost("a")}, {});
	uam::ExecutionRoutingService restored;
	UAM_ASSERT(restored.RestoreReservations({assigned.assignment}));
	UAM_ASSERT(!restored.Release("accepted", false));
	uam::ExecutionRoutingCandidate changed_mapping = RoutingHost("a");
	changed_mapping.mappings.front().destination_directory = "/different/repo";
	const uam::ExecutionRoutingDecision pinned = restored.Admit(RoutingRequest("accepted"), {changed_mapping, RoutingHost("b")}, {{"accepted", "a"}});
	UAM_ASSERT_EQ(pinned.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(pinned.assignment.destination_directory, std::string("/mapped/repo"));
	changed_mapping.runner_ready = false;
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest("accepted"), {changed_mapping}, {}).reason, uam::ExecutionRoutingReason::HostUnavailable);
	changed_mapping.runner_ready = true;
	changed_mapping.provider_configuration_identity = "different-provider-config";
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest("accepted"), {changed_mapping}, {}).reason, uam::ExecutionRoutingReason::OwnershipChanged);
	changed_mapping.provider_configuration_identity = "provider-config";
	changed_mapping.connection_identity = "different-machine";
	const uam::ExecutionRoutingDecision changed = restored.Admit(RoutingRequest("accepted"), {changed_mapping, RoutingHost("b")}, {});
	UAM_ASSERT_EQ(changed.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(changed.reason, uam::ExecutionRoutingReason::OwnershipChanged);
	UAM_ASSERT_EQ(changed.assignment.host_id, std::string("a"));
	const uam::ExecutionRoutingDecision missing = restored.Admit(RoutingRequest("accepted"), {RoutingHost("b")}, {});
	UAM_ASSERT_EQ(missing.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(missing.assignment.host_id, std::string("a"));
	UAM_ASSERT_EQ(restored.Admit(RoutingRequest("next"), {RoutingHost("a")}, {}).status, uam::ExecutionRoutingStatus::Waiting);
}

UAM_TEST(ExecutionRoutingRejectsConflictingSnapshotsWithoutChangingReservations)
{
	uam::ExecutionRoutingService service;
	const uam::ExecutionRoutingCandidate host = RoutingHost("a", 2);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("bad-host"), {host, host}, {}).status, uam::ExecutionRoutingStatus::Invalid);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("bad-owner"), {host}, {{"unknown-outbox", "a"}, {"unknown-outbox", "b"}}).status, uam::ExecutionRoutingStatus::Invalid);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("unknown-outbox"), {host}, {{"unknown-outbox", "a"}}).status, uam::ExecutionRoutingStatus::Invalid);
	const uam::ExecutionRoutingDecision assigned = service.Admit(RoutingRequest("accepted"), {host}, {});
	uam::ExecutionRoutingAssignment wrong = assigned.assignment;
	wrong.host_id = "b";
	UAM_ASSERT(!service.RestoreReservations({wrong}));
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("accepted"), {host}, {}).assignment, assigned.assignment);
	const uam::ExecutionRoutingDecision next = service.Admit(RoutingRequest("next"), {host}, {{"accepted", "a"}, {"accepted", "a"}});
	UAM_ASSERT_EQ(next.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("full"), {host}, {}).status, uam::ExecutionRoutingStatus::Waiting);
}

UAM_TEST(ExecutionRoutingAssignedIdleAutomaticChatWaitsForItsOwnHostCapacity)
{
	uam::ExecutionRoutingService service;
	const uam::ExecutionRoutingDecision initial = service.Admit(RoutingRequest("idle"), {RoutingHost("a")}, {});
	UAM_ASSERT(initial.assignment.automatic);
	UAM_ASSERT(service.Release("idle", true));
	uam::ExecutionRoutingRequest next_turn = RoutingRequest("idle");
	next_turn.assigned = initial.assignment;
	const uam::ExecutionRoutingDecision full = service.Admit(next_turn, {RoutingHost("a"), RoutingHost("b")}, {{"another-chat", "a"}});
	UAM_ASSERT_EQ(full.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(full.assignment.host_id, std::string("a"));
	// The assigned chat queued first on its computer, so a newer chat cannot take the slot freed there.
	const uam::ExecutionRoutingDecision newer = service.Admit(RoutingRequest("unrelated"), {RoutingHost("a")}, {});
	UAM_ASSERT_EQ(newer.status, uam::ExecutionRoutingStatus::Waiting);
	const uam::ExecutionRoutingDecision available = service.Admit(next_turn, {RoutingHost("a")}, {});
	UAM_ASSERT_EQ(available.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(available.assignment, initial.assignment);
	UAM_ASSERT(service.Release("idle", true));
	const uam::ExecutionRoutingDecision unrelated = service.Admit(RoutingRequest("unrelated"), {RoutingHost("a")}, {});
	UAM_ASSERT_EQ(unrelated.status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingFreedSlotGoesToTheLongestWaitingChatNotTheNewestArrival)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> host{RoutingHost("a")};
	const auto request = [](const std::string& chat, double now)
	{
		uam::ExecutionRoutingRequest value = RoutingRequest(chat);
		value.now_seconds = now;
		return value;
	};
	// The only slot is taken; two chats wait in the order they asked.
	UAM_ASSERT_EQ(service.Admit(request("first", 10.0), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("second", 10.5), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.QueuedChatIds(), (std::vector<std::string>{"first", "second"}));
	// The slot frees. A chat arriving now, and the second waiter retrying first, both stay behind the first waiter.
	UAM_ASSERT_EQ(service.Admit(request("third", 11.0), host, {}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("second", 11.2), host, {}).status, uam::ExecutionRoutingStatus::Waiting);
	const uam::ExecutionRoutingDecision first = service.Admit(request("first", 11.5), host, {});
	UAM_ASSERT_EQ(first.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(service.QueuedChatIds(), (std::vector<std::string>{"second", "third"}));
	// Retrying does not move a waiter back: when the next slot frees, the second waiter is still ahead of the third.
	UAM_ASSERT(service.Release("first", true));
	UAM_ASSERT_EQ(service.Admit(request("third", 12.0), host, {}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("second", 12.1), host, {}).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(service.Release("second", true));
	UAM_ASSERT_EQ(service.Admit(request("third", 12.2), host, {}).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(service.QueuedChatIds().empty());
}

UAM_TEST(ExecutionRoutingEarlierWaiterHoldsOneSlotAndLeavesOtherComputersUsable)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> hosts{RoutingHost("a"), RoutingHost("b")};
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("waiter"), hosts, {{"busy-a", "a"}, {"busy-b", "b"}}).status, uam::ExecutionRoutingStatus::Waiting);
	// One slot frees: it is the earlier waiter's, whichever computer it is on.
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("newer"), hosts, {{"busy-a", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	// With both free the earlier waiter needs only one of them, so the newer chat runs at once on the other.
	const uam::ExecutionRoutingDecision newer = service.Admit(RoutingRequest("newer"), hosts, {});
	UAM_ASSERT_EQ(newer.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(newer.assignment.host_id, std::string("b"));
	const uam::ExecutionRoutingDecision waiter = service.Admit(RoutingRequest("waiter"), hosts, {});
	UAM_ASSERT_EQ(waiter.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(waiter.assignment.host_id, std::string("a"));
}

UAM_TEST(ExecutionRoutingQueueOnlyHoldsComputersTheWaiterCanUse)
{
	uam::ExecutionRoutingService service;
	uam::ExecutionRoutingCandidate other_repository = RoutingHost("b");
	other_repository.mappings = {{"local:/other", "folder-b-other", "/mapped/other"}};
	uam::ExecutionRoutingRequest unmapped = RoutingRequest("other-workspace");
	unmapped.source_workspace_identity = "local:/other";
	// This chat's workspace is mapped only on b, which is full; it queues for b alone.
	UAM_ASSERT_EQ(service.Admit(unmapped, {RoutingHost("a"), other_repository}, {{"busy-b", "b"}}).status, uam::ExecutionRoutingStatus::Waiting);
	// A chat for the repository mapped on a is not held up by a waiter that could never run there.
	const uam::ExecutionRoutingDecision mapped = service.Admit(RoutingRequest("repository"), {RoutingHost("a"), other_repository}, {{"busy-b", "b"}});
	UAM_ASSERT_EQ(mapped.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(mapped.assignment.host_id, std::string("a"));
	// A chat no ready computer can take is not waiting for capacity and takes no place in the queue.
	uam::ExecutionRoutingRequest nowhere = RoutingRequest("nowhere");
	nowhere.source_workspace_identity = "local:/unmapped";
	UAM_ASSERT_EQ(service.Admit(nowhere, {RoutingHost("a")}, {}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.QueuedChatIds(), (std::vector<std::string>{"other-workspace"}));
}

UAM_TEST(ExecutionRoutingWaiterThatStopsAskingAgesOutOfTheQueue)
{
	uam::ExecutionRoutingService service;
	const std::vector<uam::ExecutionRoutingCandidate> host{RoutingHost("a")};
	const auto request = [](const std::string& chat, double now)
	{
		uam::ExecutionRoutingRequest value = RoutingRequest(chat);
		value.now_seconds = now;
		return value;
	};
	UAM_ASSERT_EQ(service.Admit(request("gone", 100.0), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	// The slot frees, but the waiter has not asked again yet: within the stale limit it keeps its place.
	UAM_ASSERT_EQ(service.Admit(request("newer", 100.0 + uam::ExecutionRoutingService::kQueueStaleSeconds), host, {}).status, uam::ExecutionRoutingStatus::Waiting);
	// Silent past the stale limit (stopped, disabled, deleted), it no longer keeps the computer idle.
	UAM_ASSERT_EQ(service.Admit(request("newer", 100.5 + uam::ExecutionRoutingService::kQueueStaleSeconds), host, {}).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(service.Release("newer", true));
	// A waiter that comes back within the forget limit still has its original place ahead of later chats.
	UAM_ASSERT_EQ(service.Admit(request("later", 110.0), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("gone", 110.5), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.QueuedChatIds(), (std::vector<std::string>{"gone", "later"}));
	UAM_ASSERT_EQ(service.Admit(request("later", 111.0), host, {}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("gone", 111.5), host, {}).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(service.Release("gone", true));
	// Silent past the forget limit, a waiter loses its ticket: asking again joins the back of the queue.
	const double forgotten = 111.0 + uam::ExecutionRoutingService::kQueueForgetSeconds + 1.0;
	UAM_ASSERT_EQ(service.Admit(request("gone", forgotten), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.Admit(request("later", forgotten + 0.5), host, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(service.QueuedChatIds(), (std::vector<std::string>{"gone", "later"}));
	UAM_ASSERT(service.Withdraw("gone"));
	UAM_ASSERT(service.Withdraw("later"));
	UAM_ASSERT(!service.Withdraw("later"));
	UAM_ASSERT(service.QueuedChatIds().empty());
}

UAM_TEST(ExecutionRoutingMovesUnstartedWorkToAnotherRemoteHostWhenItsHostIsDownFullOrOverloaded)
{
	for (int cause = 0; cause < 3; ++cause)
	{
		uam::ExecutionRoutingService service;
		const uam::ExecutionRoutingDecision initial = service.Admit(RoutingRequest("queued"), {RoutingHost("a"), RoutingHost("b")}, {});
		UAM_ASSERT_EQ(initial.assignment.host_id, std::string("a"));
		UAM_ASSERT(service.Release("queued", true));
		uam::ExecutionRoutingCandidate a = RoutingHost("a");
		std::vector<uam::ExecutionRoutingOccupancy> occupancy;
		if (cause == 0) a.runner_ready = false;
		if (cause == 1) occupancy.push_back({"busy-chat", "a"});
		if (cause == 2) a.overloaded = true;
		uam::ExecutionRoutingRequest request = RoutingRequest("queued");
		request.assigned = initial.assignment;
		// Started work stays pinned: without the unstarted flag the chat stays on its own computer. There it waits
		// for routing's count, or (overloaded) stays assigned and waits in that computer's host admission line.
		const uam::ExecutionRoutingDecision pinned = service.Admit(request, {a, RoutingHost("b")}, occupancy);
		UAM_ASSERT_EQ(pinned.status, cause == 2 ? uam::ExecutionRoutingStatus::Assigned : uam::ExecutionRoutingStatus::Waiting);
		UAM_ASSERT_EQ(pinned.assignment.host_id, std::string("a"));
		UAM_ASSERT(!pinned.moved);
		request.movable = true;
		const uam::ExecutionRoutingDecision moved = service.Admit(request, {a, RoutingHost("b")}, occupancy);
		UAM_ASSERT_EQ(moved.status, uam::ExecutionRoutingStatus::Assigned);
		UAM_ASSERT(moved.moved);
		UAM_ASSERT_EQ(moved.assignment.host_id, std::string("b"));
		UAM_ASSERT_EQ(moved.assignment.destination_folder_id, std::string("folder-b"));
		UAM_ASSERT_EQ(moved.assignment.connection_identity, std::string("connection-b"));
		UAM_ASSERT(moved.assignment.automatic);
		// The reservation follows the move, so the old computer's slot is free again.
		request.assigned = moved.assignment;
		request.movable = false;
		UAM_ASSERT_EQ(service.Admit(request, {a, RoutingHost("b")}, occupancy).assignment.host_id, std::string("b"));
	}
}

UAM_TEST(ExecutionRoutingNeverMovesUnstartedWorkToTheLocalComputerOrAnUnmappedHost)
{
	uam::ExecutionRoutingService service;
	const uam::ExecutionRoutingDecision initial = service.Admit(RoutingRequest("queued"), {RoutingHost("a")}, {});
	UAM_ASSERT(service.Release("queued", true));
	uam::ExecutionRoutingCandidate down = RoutingHost("a");
	down.runner_ready = false;
	// A local candidate fully confirmed and mapped is still never chosen automatically.
	uam::ExecutionRoutingCandidate local = RoutingHost("local", 8);
	uam::ExecutionRoutingCandidate unmapped = RoutingHost("c", 8);
	unmapped.mappings.front().source_workspace_identity = "local:/other";
	uam::ExecutionRoutingCandidate overloaded = RoutingHost("d", 8);
	overloaded.overloaded = true;
	uam::ExecutionRoutingRequest request = RoutingRequest("queued");
	request.assigned = initial.assignment;
	request.movable = true;
	const uam::ExecutionRoutingDecision waiting = service.Admit(request, {down, local, unmapped, overloaded}, {});
	UAM_ASSERT_EQ(waiting.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(waiting.reason, uam::ExecutionRoutingReason::HostUnavailable);
	UAM_ASSERT_EQ(waiting.assignment.host_id, std::string("a"));
	// Work the caller reports as running is started work, whatever the flag says.
	const uam::ExecutionRoutingDecision running = service.Admit(request, {down, RoutingHost("b")}, {{"queued", "a"}});
	UAM_ASSERT_EQ(running.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(running.assignment.host_id, std::string("a"));
	// Recovery of owned work never moves either.
	request.recovery_of_owned_work = true;
	UAM_ASSERT_EQ(service.Admit(request, {down, RoutingHost("b")}, {}).assignment.host_id, std::string("a"));
}

UAM_TEST(ExecutionRoutingPlacesNewWorkOnlyOnHostsThatAreNotOverloaded)
{
	uam::ExecutionRoutingService service;
	uam::ExecutionRoutingCandidate busy = RoutingHost("a", 4);
	busy.overloaded = true;
	const uam::ExecutionRoutingDecision placed = service.Admit(RoutingRequest("new"), {busy, RoutingHost("b", 4)}, {{"x", "b"}, {"y", "b"}});
	UAM_ASSERT_EQ(placed.assignment.host_id, std::string("b"));
	UAM_ASSERT(!placed.moved);
	UAM_ASSERT_EQ(service.Admit(RoutingRequest("only-overloaded"), {busy}, {}).status, uam::ExecutionRoutingStatus::Waiting);
}

UAM_TEST(ExecutionRoutingOnlyOwnedRecoveryBypassesChangedOptInAndFullCapacity)
{
	uam::ExecutionRoutingService original;
	const uam::ExecutionRoutingDecision initial = original.Admit(RoutingRequest("owned"), {RoutingHost("a")}, {});
	uam::ExecutionRoutingService restored;
	UAM_ASSERT(restored.RestoreReservations({initial.assignment}));
	uam::ExecutionRoutingCandidate unconfirmed = RoutingHost("a");
	unconfirmed.provider_confirmed = false;
	unconfirmed.pool_enabled = false;
	uam::ExecutionRoutingRequest request = RoutingRequest("owned");
	request.assigned = initial.assignment;
	request.automatic_enabled = false;
	UAM_ASSERT_EQ(restored.Admit(request, {unconfirmed, RoutingHost("b")}, {{"another-chat", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	request.recovery_of_owned_work = true;
	const uam::ExecutionRoutingDecision recovered = restored.Admit(request, {unconfirmed, RoutingHost("b")}, {{"another-chat", "a"}});
	UAM_ASSERT_EQ(recovered.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(recovered.assignment, initial.assignment);
	unconfirmed.runner_ready = false;
	UAM_ASSERT_EQ(restored.Admit(request, {unconfirmed, RoutingHost("b")}, {}).reason, uam::ExecutionRoutingReason::HostUnavailable);
	request.chat_id = "unknown";
	request.assigned = {};
	UAM_ASSERT_EQ(restored.Admit(request, {RoutingHost("b")}, {}).status, uam::ExecutionRoutingStatus::Invalid);
}

#include "app/execution_routing_integration.h"
#include "app/host_load_integration.h"
#include "common/utils/hash_utils.h"
#include "remote/runner_protocol.h"
#include "common/runtime/provider_cli_compatibility_service.h"

UAM_TEST(ExecutionRoutingPollWithdrawsTheQueuePlaceOfADeletedChat)
{
	uam::AppState app;
	app.execution_routing_service = std::make_shared<uam::ExecutionRoutingService>();
	ChatSession kept;
	kept.id = "kept";
	app.chats.push_back(kept);
	UAM_ASSERT_EQ(app.execution_routing_service->Admit(RoutingRequest("deleted"), {RoutingHost("a")}, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(app.execution_routing_service->Admit(RoutingRequest("kept"), {RoutingHost("a")}, {{"busy", "a"}}).status, uam::ExecutionRoutingStatus::Waiting);
	(void)uam::PollExecutionRouting(app);
	// The deleted chat's place goes at once; an existing chat keeps its own.
	UAM_ASSERT_EQ(app.execution_routing_service->QueuedChatIds(), (std::vector<std::string>{"kept"}));
}

namespace
{
	void ConfigureRoutingFixture(uam::AppState& app, const fs::path& root)
	{
		app.data_root = root / "data";
		app.provider_profiles.push_back(ProviderProfileStore::DefaultCodexProfile());
		ExecutionHost host;
		host.id = "remote";
		host.transport = "ssh";
		host.ssh_alias = "fixture-no-ssh";
		host.platform = "linux";
		host.architecture = "x86_64";
		host.runner_status = "ready";
		host.runner_version = "test-version";
		host.runner_protocol_version = uam::remote::kRunnerProtocolVersion;
		app.settings.execution_hosts.push_back(host);
		uam::CliProviderVersionState version;
		version.provider_id = "codex-cli";
		version.execution_host = host;
		version.checked = version.supported = true;
		version.installed_version = "0.114.0";
		app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", host.id)] = version;
		app.folders.push_back({"source", "Source", (root / "repo").string(), false, "local"});
		app.folders.push_back({"destination", "Destination", "/mapped/repo", false, "remote"});
		app.settings.execution_routing.enabled = true;
		ExecutionRoutingHostPolicy policy;
		policy.host_id = "remote";
		policy.enabled = true;
		policy.max_active_turns = 1;
		policy.provider_confirmations.push_back({"codex-cli", uam::ExecutionRoutingConnectionIdentity(host),
		    uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote")});
		policy.workspace_mappings.push_back({"source", (root / "repo").string(), "destination"});
		app.settings.execution_routing.hosts.push_back(policy);
		ChatSession chat = ChatDomainService().CreateNewChat("source", "codex-cli");
		chat.id = "automatic-chat";
		chat.workspace_directory = (root / "repo").string();
		chat.routing_mode = "automatic";
		chat.routing_source_folder_id = "source";
		chat.routing_source_directory = chat.workspace_directory;
		app.chats.push_back(chat);
	}
}

UAM_TEST(ProviderSwitchKeepsAnAutomaticAssignmentAdmissibleForTheNewProvider)
{
	TempDir temp("uam-routing-provider-switch");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	const ProviderProfile claude = ProviderProfileStore::DefaultClaudeProfile();
	app.provider_profiles.push_back(claude);
	const ExecutionHost& host = app.settings.execution_hosts.back();
	uam::CliProviderVersionState version;
	version.provider_id = claude.id;
	version.execution_host = host;
	version.checked = version.supported = true;
	version.installed_version = "2.0.0";
	app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey(claude.id, host.id)] = version;
	app.settings.execution_routing.hosts.front().provider_confirmations.push_back({claude.id, uam::ExecutionRoutingConnectionIdentity(host), uam::ExecutionRoutingProviderIdentity(app, claude, host.id)});
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(uam::SwitchChatProvider(app, app.chats.front().id, claude.id), uam::ChatProviderSwitchResult::Changed);
	const uam::ExecutionRoutingDecision after = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(after.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(after.assignment.host_id, std::string("remote"));
	UAM_ASSERT_EQ(after.assignment.provider_configuration_identity, uam::ExecutionRoutingProviderIdentity(app, claude, host.id));
}

namespace
{
	/// Background work holds both of this computer's background places, so the repository check may not start.
	void FillLocalBackgroundBudget(uam::AppState& app)
	{
		app.host_admission = std::make_shared<uam::host_admission::HostAdmission>();
		uam::RefreshHostAdmission(app, uam::GetAppTimeSeconds());
		for (const std::string& key : {std::string("memory:one"), std::string("memory:two")})
		{
			uam::host_admission::Request job;
			job.key = key;
			job.host_id = "local";
			job.work_class = uam::host_admission::WorkClass::Background;
			job.hold = true;
			job.now_s = uam::GetAppTimeSeconds();
			UAM_ASSERT(app.host_admission->Admit(job).admitted);
		}
	}

	const std::string kHeldRepositoryCheck = "The repository check before this start is held. Waiting for this computer (background 2/2).";
}

UAM_TEST(RoutedLaunchHeldByBackgroundLimitsSaysWhyAndRunAnywayStartsTheCheck)
{
	TempDir temp("uam-routing-held-check");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.settings.execution_routing.hosts.front().workspace_mappings.clear();
	ChatSession& chat = app.chats.front();
	chat.workspace_isolation_kind.clear(); // No worktree to prepare first.
	app.repository_route_workspaces = uam::CaptureRepositoryRouteWorkspaces(app.folders, app.settings.execution_hosts);
	for (uam::RepositoryRouteWorkspace& workspace : app.repository_route_workspaces)
		workspace.repository = uam::RepositoryRouteIdentity{"git", "github.com/Owner/Repo", ""};
	app.repository_route_data_root = app.data_root;
	app.repository_route_observed_at_s = uam::GetAppTimeSeconds();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(chat.execution_host_id, std::string("remote"));
	app.repository_route_observed_at_s -= 31.0;
	FillLocalBackgroundBudget(app);

	std::string message;
	UAM_ASSERT_EQ(uam::PrepareRepositoryRouteLaunch(app, chat, message), uam::RepositoryRouteLaunchState::Held);
	UAM_ASSERT_EQ(message, kHeldRepositoryCheck);

	app.acp_sessions.push_back(std::make_unique<uam::AcpSessionState>());
	uam::AcpSessionState& session = *app.acp_sessions.back();
	session.chat_id = chat.id;
	session.provider_id = chat.provider_id;
	UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, session, chat));
	UAM_ASSERT(session.reconnect_pending && !session.running);
	const auto wait = [&app]() { return uam::StateSerializer::Serialize(app).at("chats").front().at("acpSession").at("computePoolWait"); };
	UAM_ASSERT_EQ(wait().at("message").get<std::string>(), kHeldRepositoryCheck);
	UAM_ASSERT(wait().at("runAnyway").get<bool>());

	(void)app.host_admission->Release("turn:" + chat.id); // The computer has one place, which the structured start holds.
	uam::CliTerminalState terminal;
	terminal.attached_chat_id = chat.id;
	UAM_ASSERT(uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT_EQ(terminal.host_admission_wait, kHeldRepositoryCheck);
	UAM_ASSERT(terminal.host_admission_run_anyway_offered && terminal.should_launch);
	UAM_ASSERT(app.repository_route_refresh == nullptr);

	UAM_ASSERT(uam::compute_pools::RunHeldWorkAnyway(app, chat.id));
	// The click starts the check; it does not lift the limit of the computer the turn runs on.
	UAM_ASSERT(!session.host_admission_run_anyway && !terminal.host_admission_run_anyway);
	UAM_ASSERT(uam::acp_detail::StartAcpProcessForChat(app, session, chat));
	UAM_ASSERT(app.repository_route_refresh != nullptr);
	UAM_ASSERT_EQ(wait().at("message").get<std::string>(), std::string("Checking that the assigned checkout is still the same repository."));
	UAM_ASSERT(!wait().at("runAnyway").get<bool>());
}

UAM_TEST(RoutingWaitForAFirstComputerNamesAHeldRepositoryCheckAndRunAnywayStartsIt)
{
	TempDir temp("uam-routing-held-first-check");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.settings.execution_routing.hosts.front().workspace_mappings.clear();
	ChatSession& chat = app.chats.front();
	FillLocalBackgroundBudget(app);
	uam::CliTerminalState terminal;
	terminal.attached_chat_id = chat.id;
	UAM_ASSERT(uam::StartCliTerminalForChat(app, terminal, chat, 24, 80));
	UAM_ASSERT_EQ(app.execution_routing_waits.at(chat.id), kHeldRepositoryCheck);
	UAM_ASSERT_EQ(terminal.host_admission_wait, kHeldRepositoryCheck);
	UAM_ASSERT(terminal.host_admission_run_anyway_offered);
	UAM_ASSERT(app.repository_route_refresh == nullptr);

	terminal.attached_chat_id = chat.id;
	app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>(std::move(terminal)));
	uam::CliTerminalState& view = *app.cli_terminals.back();
	UAM_ASSERT(uam::compute_pools::RunHeldWorkAnyway(app, chat.id));
	UAM_ASSERT(!view.host_admission_run_anyway);
	UAM_ASSERT(app.repository_route_refresh != nullptr);
	UAM_ASSERT(uam::StartCliTerminalForChat(app, view, chat, 24, 80));
	UAM_ASSERT(uam::RepositoryCheckHeldForRouting(app, chat.id).empty());
	UAM_ASSERT(view.host_admission_wait.empty() && !view.host_admission_run_anyway_offered);
}

UAM_TEST(ExecutionRoutingSettingsRoundTripAndInvalidInputAreAtomic)
{
	TempDir temp("uam-routing-settings");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	const nlohmann::json original = SettingsStore::SerializeExecutionRoutingSettings(app.settings.execution_routing);
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", app.settings));
	AppSettings loaded;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", loaded).loaded);
	UAM_ASSERT_EQ(SettingsStore::SerializeExecutionRoutingSettings(loaded.execution_routing), original);
	std::string error;
	nlohmann::json invalid = original;
	invalid["hosts"][0]["maxActiveTurns"] = -1;
	UAM_ASSERT(!SettingsStore::ParseExecutionRoutingSettings(invalid, loaded.execution_routing, error));
	UAM_ASSERT(!error.empty());
	UAM_ASSERT_EQ(SettingsStore::SerializeExecutionRoutingSettings(loaded.execution_routing), original);
	invalid = original;
	invalid["hosts"].push_back(original["hosts"][0]);
	UAM_ASSERT(!SettingsStore::ParseExecutionRoutingSettings(invalid, loaded.execution_routing, error));
	UAM_ASSERT_EQ(SettingsStore::SerializeExecutionRoutingSettings(loaded.execution_routing), original);
}

UAM_TEST(ExecutionRoutingPersistsRemoteAssignmentWithExplicitSshWorktreeParity)
{
	TempDir temp("uam-routing-assignment");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	UAM_ASSERT_EQ(app.chats.front().workspace_isolation_kind, std::string(uam::paths::kPendingGitWorktreeIsolationKind));
	const uam::ExecutionRoutingDecision decision = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(decision.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote"));
	UAM_ASSERT_EQ(app.chats.front().folder_id, std::string("destination"));
	UAM_ASSERT_EQ(app.chats.front().workspace_directory, std::string("/mapped/repo"));
	UAM_ASSERT(app.chats.front().workspace_worktree_directory.empty());
	UAM_ASSERT(!fs::exists(temp.root / "repo"));
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, "automatic-chat");
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->routing_mode, std::string("automatic"));
	UAM_ASSERT_EQ(persisted->routing_source_directory, (temp.root / "repo").string());
	UAM_ASSERT_EQ(persisted->execution_host_id, std::string("remote"));
	UAM_ASSERT(persisted->routing_reservation_pending);
	UAM_ASSERT(!persisted->routing_assigned_connection_identity.empty());
	UAM_ASSERT(app.acp_sessions.empty());
	UAM_ASSERT(app.cli_terminals.empty());
}

UAM_TEST(ExecutionRoutingMovesAQueuedChatWithItsPendingReservationOffADownHost)
{
	TempDir temp("uam-routing-move-unstarted");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ExecutionHost second = *std::ranges::find(app.settings.execution_hosts, std::string("remote"), &ExecutionHost::id);
	second.id = "remote-b";
	second.ssh_alias = "fixture-no-ssh-b";
	app.settings.execution_hosts.push_back(second);
	uam::CliProviderVersionState version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", "remote")];
	version.execution_host = second;
	app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("codex-cli", second.id)] = version;
	app.folders.push_back({"destination-b", "Destination B", "/mapped/repo-b", false, "remote-b"});
	ExecutionRoutingHostPolicy policy = app.settings.execution_routing.hosts.front();
	policy.host_id = "remote-b";
	policy.provider_confirmations = {{"codex-cli", uam::ExecutionRoutingConnectionIdentity(second), uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote-b")}};
	policy.workspace_mappings = {{"source", (temp.root / "repo").string(), "destination-b"}};
	app.settings.execution_routing.hosts.push_back(policy);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote"));
	// The chat is still queued: its reservation is pending and nothing has started. Its computer then fails its check.
	UAM_ASSERT(app.chats.front().routing_reservation_pending);
	const auto host = [&app](const std::string& id) -> ExecutionHost& { return *std::ranges::find(app.settings.execution_hosts, id, &ExecutionHost::id); };
	host("remote").runner_status = "error";
	const uam::ExecutionRoutingDecision moved = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(moved.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(moved.moved);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote-b"));
	UAM_ASSERT_EQ(app.chats.front().folder_id, std::string("destination-b"));
	UAM_ASSERT_EQ(app.chats.front().workspace_directory, std::string("/mapped/repo-b"));
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, "automatic-chat");
	UAM_ASSERT(persisted.has_value() && persisted->execution_host_id == "remote-b" && persisted->routing_reservation_pending);
	// Once the chat has a provider session it has started, and it stays on its computer.
	host("remote-b").runner_status = "error";
	host("remote").runner_status = "ready";
	app.chats.front().native_session_id = "native-started";
	const uam::ExecutionRoutingDecision pinned = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT(!pinned.moved);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote-b"));
}

UAM_TEST(ExecutionRoutingMaterializedWorktreeWithoutExactMappingWaitsWithoutMutation)
{
	TempDir temp("uam-routing-worktree-mapping");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.chats.front().workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	app.chats.front().workspace_worktree_directory = (temp.root / "repo-worktree").string();
	const uam::ExecutionRoutingDecision decision = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(decision.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("local"));
	UAM_ASSERT_EQ(app.chats.front().folder_id, std::string("source"));
	UAM_ASSERT(app.chats.front().routing_assigned_connection_identity.empty());
	UAM_ASSERT(!fs::exists(AppPaths::UamChatFilePath(app.data_root, "automatic-chat")));
	// One plain line without computer names; the reasons per computer travel beside it.
	UAM_ASSERT_EQ(app.execution_routing_waits["automatic-chat"], std::string("No computer can take this chat yet: 1 no folder."));
	UAM_ASSERT_EQ(uam::RoutingWaitHostsForFrontend(app, "automatic-chat"), nlohmann::json::parse(R"([{"hostId":"remote","reason":"noMapping"}])"));
	// Reasons recorded for an earlier wait are not shown beside a different one.
	app.execution_routing_waits["automatic-chat"] = "Waiting for routing admission before the first turn.";
	UAM_ASSERT(uam::RoutingWaitHostsForFrontend(app, "automatic-chat").empty());
}

UAM_TEST(ExecutionRoutingFailedAssignmentSaveReleasesOnlyPrelaunchReservation)
{
	TempDir temp("uam-routing-save-failure");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	std::ofstream blocked(app.data_root);
	blocked << "not-a-directory";
	blocked.close();
	const uam::ExecutionRoutingDecision failed = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(failed.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("local"));
	UAM_ASSERT_EQ(app.chats.front().folder_id, std::string("source"));
	UAM_ASSERT(!app.chats.front().routing_reservation_pending);
	UAM_ASSERT(app.chats.front().routing_assigned_connection_identity.empty());
	app.data_root = temp.root / "repaired-data";
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingIdleNativeIdDoesNotOccupyButLiveTerminalDoes)
{
	TempDir temp("uam-routing-occupancy");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ChatSession idle;
	idle.id = "idle-native";
	idle.execution_host_id = "remote";
	idle.native_session_id = "persisted-native";
	idle.remote_process_exists = true;
	app.chats.push_back(idle);
	UAM_ASSERT(!uam::ExecutionRoutingOwnsWork(app, app.chats.back()));
	std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
	terminal->attached_chat_id = "idle-native";
	terminal->running = true;
	terminal->generation_in_progress = false;
	app.cli_terminals.push_back(std::move(terminal));
	UAM_ASSERT(uam::ExecutionRoutingOwnsWork(app, app.chats.back()));
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	app.cli_terminals.front()->running = false;
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingRestartRestoresOutboxOwnershipButNotIdleNativeAssignments)
{
	TempDir temp("uam-routing-restart");
	uam::AppState original;
	ConfigureRoutingFixture(original, temp.root);
	const ChatSession fresh = original.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(original, original.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	ChatSession idle = original.chats.front();
	idle.routing_reservation_pending = false;
	idle.native_session_id = "owned-native-id";
	idle.remote_process_exists = true;
	UAM_ASSERT(ChatRepository::SaveChat(original.data_root, idle));

	uam::AppState restored;
	ConfigureRoutingFixture(restored, temp.root);
	restored.chats.front() = idle;
	ChatSession next = fresh;
	next.id = "next-chat";
	restored.chats.push_back(next);
	UAM_ASSERT(uam::RestoreExecutionRoutingReservations(restored));
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Assigned);

	uam::AppState uncertain;
	ConfigureRoutingFixture(uncertain, temp.root);
	idle.remote_prompt_delivery_id = "accepted-receipt-not-confirmed";
	idle.remote_prompt_delivery_payload = "exact-owned-payload";
	uncertain.chats.front() = idle;
	uncertain.chats.push_back(next);
	UAM_ASSERT(uam::RestoreExecutionRoutingReservations(uncertain));
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(uncertain, uncertain.chats.back()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(uncertain.chats.front().execution_host_id, std::string("remote"));
	UAM_ASSERT_EQ(uncertain.chats.front().remote_prompt_delivery_payload, std::string("exact-owned-payload"));
}

UAM_TEST(ExecutionRoutingUnavailableOrStaleProviderObservationCannotBeAdmitted)
{
	TempDir temp("uam-routing-provider-readiness");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	const std::string key = CliProviderVersionStateKey("codex-cli", "remote");
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id.at(key);
	version.checked = false;
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	version.checked = true;
	version.supported = false;
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	version.supported = true;
	version.execution_host.ssh_alias = "old-connection";
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	version.execution_host = app.settings.execution_hosts.back();
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingDisabledProviderWaitsUntilHostReenabled)
{
	TempDir temp("uam-routing-provider-availability");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	UAM_ASSERT(uam::provider_availability::Set(app.settings, "codex", "remote", false));
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("local"));
	UAM_ASSERT(uam::provider_availability::Set(app.settings, "codex", "remote", true));
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote"));
}

UAM_TEST(ExecutionRoutingUnknownRestartReservationRequiresDurableAcknowledgedRelease)
{
	TempDir temp("uam-routing-unknown-reservation");
	uam::AppState original;
	ConfigureRoutingFixture(original, temp.root);
	const ChatSession fresh = original.chats.front();
	const uam::ExecutionRoutingDecision assigned = uam::AdmitExecutionRouting(original, original.chats.front(), true);
	UAM_ASSERT_EQ(assigned.status, uam::ExecutionRoutingStatus::Assigned);
	uam::AppState restored;
	ConfigureRoutingFixture(restored, temp.root);
	restored.chats.front() = original.chats.front();
	ChatSession next = fresh;
	next.id = "next-chat";
	restored.chats.push_back(next);
	UAM_ASSERT(uam::RestoreExecutionRoutingReservations(restored));
	(void)uam::PollExecutionRouting(restored);
	UAM_ASSERT(restored.chats.front().routing_reservation_pending);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.front(), true).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Waiting);
	std::string error;
	UAM_ASSERT(!uam::ReleaseUnresolvedExecutionRouting(restored, assigned.assignment, false, error));
	uam::ExecutionRoutingAssignment stale = assigned.assignment;
	stale.connection_identity = "stale";
	UAM_ASSERT(!uam::ReleaseUnresolvedExecutionRouting(restored, stale, true, error));
	std::unique_ptr<uam::CliTerminalState> terminal = std::make_unique<uam::CliTerminalState>();
	terminal->attached_chat_id = restored.chats.front().id;
	terminal->running = true;
	restored.cli_terminals.push_back(std::move(terminal));
	UAM_ASSERT(!uam::ReleaseUnresolvedExecutionRouting(restored, assigned.assignment, true, error));
	restored.cli_terminals.front()->running = false;
	const fs::path valid_data = restored.data_root;
	restored.data_root = temp.root / "blocked";
	std::ofstream blocked(restored.data_root);
	blocked << "not-a-directory";
	blocked.close();
	UAM_ASSERT(!uam::ReleaseUnresolvedExecutionRouting(restored, assigned.assignment, true, error));
	UAM_ASSERT(restored.chats.front().routing_reservation_pending);
	restored.data_root = valid_data;
	UAM_ASSERT(uam::ReleaseUnresolvedExecutionRouting(restored, assigned.assignment, true, error));
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(restored.data_root, assigned.assignment.chat_id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT(!persisted->routing_reservation_pending);
	restored.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingVerifiedReattachedOwnerSettlesAndReleasesReservation)
{
	TempDir temp("uam-routing-reattached-owner");
	uam::AppState original;
	ConfigureRoutingFixture(original, temp.root);
	const ChatSession fresh = original.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(original, original.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	uam::AppState restored;
	ConfigureRoutingFixture(restored, temp.root);
	restored.chats.front() = original.chats.front();
	ChatSession next = fresh;
	next.id = "next-chat";
	restored.chats.push_back(next);
	UAM_ASSERT(uam::RestoreExecutionRoutingReservations(restored));
	std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = restored.chats.front().id;
	session->provider_id = restored.chats.front().provider_id;
	session->process_execution_host_id = "remote";
	session->running = session->session_ready = session->processing = true;
	restored.acp_sessions.push_back(std::move(session));
	UAM_ASSERT(uam::PollExecutionRouting(restored));
	UAM_ASSERT(!restored.execution_routing_restored_unresolved_chat_ids.contains(restored.chats.front().id));
	UAM_ASSERT(restored.chats.front().routing_reservation_pending);
	restored.acp_sessions.front()->processing = false;
	restored.execution_routing_next_poll_s = 0;
	UAM_ASSERT(uam::PollExecutionRouting(restored));
	UAM_ASSERT(!restored.chats.front().routing_reservation_pending);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingAssignedWorktreeKeepsRegisteredBaseOwnership)
{
	TempDir temp("uam-routing-assigned-worktree");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	app.chats.front().workspace_isolation_kind = uam::paths::kGitWorktreeIsolationKind;
	app.chats.front().workspace_worktree_directory = "/mapped/worktree";
	app.chats.front().routing_reservation_pending = false;
	app.execution_routing_service = std::make_shared<uam::ExecutionRoutingService>();
	app.execution_routing_reserved_chat_ids.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(app.chats.front().workspace_directory, std::string("/mapped/repo"));
	UAM_ASSERT_EQ(app.chats.front().workspace_worktree_directory, std::string("/mapped/worktree"));
}

UAM_TEST(ExecutionRoutingMcpChangesInvalidateHostConfirmation)
{
	for (int variation = 0; variation < 3; ++variation)
	{
		TempDir temp("uam-routing-mcp-identity");
		uam::AppState app;
		ConfigureRoutingFixture(app, temp.root);
		McpServerConfiguration server;
		server.id = "private-fixture";
		server.execution_host_id = "remote";
		server.command = "must-not-start";
		server.environment.push_back({"PRIVATE_FIXTURE", "", "before"});
		app.settings.mcp_servers.push_back(server);
		const std::string confirmed = uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote");
		app.settings.execution_routing.hosts.front().provider_confirmations.front().provider_configuration_identity = confirmed;
		if (variation == 0) app.settings.mcp_servers.front().command = "must-not-start-changed";
		else if (variation == 1) app.settings.mcp_servers.front().environment.front().value = "after";
		else app.settings.mcp_servers.front().enabled = false;
		const std::string changed = uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote");
		UAM_ASSERT(changed != confirmed);
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
		UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("local"));
		app.settings.execution_routing.hosts.front().provider_confirmations.front().provider_configuration_identity = changed;
		app.execution_routing_retry_at_by_chat_id.clear();
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
		UAM_ASSERT_EQ(app.chats.front().execution_host_id, std::string("remote"));
	}
}

namespace
{
	/// Runs host recovery until the condition holds; each contact finishes on its own thread.
	template <typename Condition>
	bool PollRemoteHostRecoveryUntil(uam::AppState& app, Condition condition)
	{
		for (int attempt = 0; attempt < 600 && !condition(); ++attempt)
		{
			(void)uam::PollRemoteHostRecovery(app);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return condition();
	}

	void ConfirmCurrentRoutingConfiguration(uam::AppState& app)
	{
		ExecutionRoutingProviderConfirmation& confirmation = app.settings.execution_routing.hosts.front().provider_confirmations.front();
		confirmation.connection_identity = uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back());
		confirmation.provider_configuration_identity = uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote");
		app.execution_routing_retry_at_by_chat_id.clear();
	}
}

UAM_TEST(ExecutionRoutingHelperUpdateDoesNotChangeTheAssignedConnection)
{
	TempDir temp("uam-routing-helper-update");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	const std::string before = uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back());
	app.settings.execution_hosts.back().runner_version = "updated-helper";
	UAM_ASSERT_EQ(uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back()), before);
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
}

UAM_TEST(ExecutionRoutingIdleAssignmentAdoptsAConfirmedConfigurationChange)
{
	TempDir temp("uam-routing-restamp");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ChatSession& chat = app.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	const std::string assigned_connection = chat.routing_assigned_connection_identity;
	const std::string assigned_provider = chat.routing_assigned_provider_configuration_identity;
	app.settings.execution_hosts.back().ssh_alias = "fixture-renamed-alias";
	app.settings.provider_extra_flags = "--changed-default";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	// Until the user confirms the provider on the changed configuration, the chat waits and keeps its assignment.
	const uam::ExecutionRoutingDecision unconfirmed = uam::AdmitExecutionRouting(app, chat);
	UAM_ASSERT_EQ(unconfirmed.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(unconfirmed.reason, uam::ExecutionRoutingReason::OwnershipChanged);
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, assigned_connection);
	ConfirmCurrentRoutingConfiguration(app);
	const uam::ExecutionRoutingDecision adopted = uam::AdmitExecutionRouting(app, chat);
	UAM_ASSERT_EQ(adopted.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(adopted.assignment.host_id, std::string("remote"));
	UAM_ASSERT(chat.routing_assigned_connection_identity != assigned_connection);
	UAM_ASSERT(chat.routing_assigned_provider_configuration_identity != assigned_provider);
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back()));
	UAM_ASSERT_EQ(chat.workspace_directory, std::string("/mapped/repo"));
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(app.data_root, chat.id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT_EQ(persisted->routing_assigned_connection_identity, chat.routing_assigned_connection_identity);
	UAM_ASSERT_EQ(persisted->routing_assigned_provider_configuration_identity, chat.routing_assigned_provider_configuration_identity);
	UAM_ASSERT(app.execution_routing_waits.find(chat.id) == app.execution_routing_waits.end());
}

UAM_TEST(ExecutionRoutingOwnedWorkKeepsItsConnectionAndAdoptsOnlyProviderSettings)
{
	TempDir temp("uam-routing-restamp-owned");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ChatSession& chat = app.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	chat.remote_active_turn_id = "turn-still-running";
	UAM_ASSERT(uam::ExecutionRoutingOwnsWork(app, chat));
	const std::string assigned_connection = chat.routing_assigned_connection_identity;
	const std::string assigned_provider = chat.routing_assigned_provider_configuration_identity;
	// A provider setting edited during the turn must not stop the chat reattaching to its own process.
	app.settings.provider_extra_flags = "--changed-default";
	const uam::ExecutionRoutingDecision reattached = uam::AdmitExecutionRouting(app, chat);
	UAM_ASSERT_EQ(reattached.status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, assigned_connection);
	UAM_ASSERT(chat.routing_assigned_provider_configuration_identity != assigned_provider);
	// A changed connection may be another machine: the turn stays where it is until it is stopped, even once confirmed.
	app.settings.execution_hosts.back().ssh_alias = "fixture-other-machine";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	ConfirmCurrentRoutingConfiguration(app);
	const uam::ExecutionRoutingDecision held = uam::AdmitExecutionRouting(app, chat);
	UAM_ASSERT_EQ(held.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(held.reason, uam::ExecutionRoutingReason::OwnershipChanged);
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, assigned_connection);
	UAM_ASSERT(app.execution_routing_waits[chat.id].find("Stop the turn") != std::string::npos);
	// The turn ended but its provider process is kept on the old connection: adopting now would orphan it.
	chat.remote_active_turn_id.clear();
	chat.remote_process_exists = true;
	UAM_ASSERT(!uam::ExecutionRoutingOwnsWork(app, chat));
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, assigned_connection);
	UAM_ASSERT(app.execution_routing_waits[chat.id].find("kept provider process") != std::string::npos);
	chat.remote_process_exists = false;
	std::unique_ptr<uam::AcpSessionState> attached = std::make_unique<uam::AcpSessionState>();
	attached->chat_id = chat.id;
	attached->running = true;
	app.acp_sessions.push_back(std::move(attached));
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Waiting);
	app.acp_sessions.clear();
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(chat.routing_assigned_connection_identity != assigned_connection);
}

UAM_TEST(ExecutionRoutingPendingRelaunchWaitsForConfirmationOfChangedProviderSettings)
{
	TempDir temp("uam-routing-restamp-relaunch");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ChatSession& chat = app.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	const std::string assigned_provider = chat.routing_assigned_provider_configuration_identity;
	// A pending restart is owned work that will launch: it must not launch on settings nobody confirmed.
	chat.remote_restart_pending = true;
	UAM_ASSERT(uam::ExecutionRoutingOwnsWork(app, chat));
	app.settings.execution_hosts.back().instruction_text = "Changed host guidance";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	UAM_ASSERT(uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote") != assigned_provider);
	const uam::ExecutionRoutingDecision unconfirmed = uam::AdmitExecutionRouting(app, chat);
	UAM_ASSERT_EQ(unconfirmed.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(unconfirmed.reason, uam::ExecutionRoutingReason::OwnershipChanged);
	UAM_ASSERT_EQ(chat.routing_assigned_provider_configuration_identity, assigned_provider);
	ConfirmCurrentRoutingConfiguration(app);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(chat.routing_assigned_provider_configuration_identity != assigned_provider);
}

namespace
{
	std::string RoutingFixtureHash(const std::string& serialized)
	{
		std::uint64_t digest = uam::hashing::kFnv1a64OffsetBasis;
		uam::hashing::UpdateFnv1a64(digest, reinterpret_cast<const unsigned char*>(serialized.data()), serialized.size());
		std::ostringstream output;
		output << std::hex << digest;
		return output.str();
	}

	/// The connection identity as releases before this format change saved it, built here from its field list.
	std::string SavedOldFormatConnectionIdentity(const ExecutionHost& host)
	{
		return RoutingFixtureHash(nlohmann::json::array({host.id, host.transport, host.ssh_alias, host.platform, host.architecture, host.runner_version, host.runner_protocol_version, host.runner_directory, host.instruction_file, host.instruction_text ? nlohmann::json(*host.instruction_text) : nlohmann::json(nullptr)}).dump());
	}

	/// The old provider identity had no host instructions, which are now its last two fields.
	std::string SavedOldFormatProviderIdentity(const uam::AppState& app, const ProviderProfile& provider)
	{
		nlohmann::json fields = nlohmann::json::parse(uam::ExecutionRoutingProviderConfiguration(app, provider, "remote"));
		fields.erase(fields.size() - 1);
		fields.erase(fields.size() - 1);
		return RoutingFixtureHash(fields.dump());
	}

	/// An assigned idle chat and a confirmation exactly as an earlier release saved them.
	void SaveRoutingFixtureInOldFormat(uam::AppState& app)
	{
		ChatSession& chat = app.chats.front();
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
		const std::string connection = SavedOldFormatConnectionIdentity(app.settings.execution_hosts.back());
		const std::string provider = SavedOldFormatProviderIdentity(app, app.provider_profiles.front());
		UAM_ASSERT(connection != chat.routing_assigned_connection_identity);
		UAM_ASSERT(provider != chat.routing_assigned_provider_configuration_identity);
		chat.routing_assigned_connection_identity = connection;
		chat.routing_assigned_provider_configuration_identity = provider;
		chat.routing_reservation_pending = false;
		chat.routing_reservation_runner_version.clear();
		chat.routing_identity_current_format = false;
		app.settings.execution_routing.hosts.front().provider_confirmations.front() = {"codex-cli", connection, provider};
		app.execution_routing_service.reset();
		app.execution_routing_reserved_chat_ids.clear();
		app.execution_routing_retry_at_by_chat_id.clear();
	}
}

UAM_TEST(ExecutionRoutingUpgradeCarriesUnchangedOldFormatIdentitiesForward)
{
	TempDir temp("uam-routing-upgrade");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.settings.execution_hosts.back().instruction_text = "Saved host guidance";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	ConfirmCurrentRoutingConfiguration(app);
	SaveRoutingFixtureInOldFormat(app);
	ChatSession& chat = app.chats.front();
	UAM_ASSERT(uam::MigrateExecutionRoutingIdentities(app));
	const ExecutionRoutingProviderConfirmation& confirmation = app.settings.execution_routing.hosts.front().provider_confirmations.front();
	UAM_ASSERT_EQ(confirmation.connection_identity, uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back()));
	UAM_ASSERT_EQ(confirmation.provider_configuration_identity, uam::ExecutionRoutingProviderIdentity(app, app.provider_profiles.front(), "remote"));
	UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, confirmation.connection_identity);
	UAM_ASSERT_EQ(chat.routing_assigned_provider_configuration_identity, confirmation.provider_configuration_identity);
	// The rewrite is saved, so a helper update after this start cannot make the saved identity unprovable.
	UAM_ASSERT(chat.routing_identity_current_format);
	UAM_ASSERT(app.pending_chat_save_at_by_chat_id.contains(chat.id));
	// Nothing changed, so nobody is asked: the chat is admitted as before the upgrade.
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(!uam::MigrateExecutionRoutingIdentities(app));
	// A chat loaded only after startup is carried forward at its admission.
	uam::AppState late;
	ConfigureRoutingFixture(late, temp.root / "late");
	SaveRoutingFixtureInOldFormat(late);
	const std::string old_stamp = late.chats.front().routing_assigned_connection_identity;
	ChatSession held = late.chats.front();
	late.chats.clear();
	UAM_ASSERT(uam::MigrateExecutionRoutingIdentities(late));
	late.chats.push_back(held);
	UAM_ASSERT_EQ(late.chats.front().routing_assigned_connection_identity, old_stamp);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(late, late.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(late.chats.front().routing_assigned_connection_identity != old_stamp);
}

UAM_TEST(ExecutionRoutingOldFormatIdentityAfterAHelperUpdateAsksOnlyForConfirmation)
{
	// Saved by an earlier version, then the helper was updated: the saved identity can no longer be proven
	// unchanged, and nothing can tell whether the connection changed. The wait must name an action that works.
	for (int state = 0; state < 2; ++state)
	{
		TempDir temp("uam-routing-upgrade-unprovable");
		uam::AppState app;
		ConfigureRoutingFixture(app, temp.root);
		SaveRoutingFixtureInOldFormat(app);
		ChatSession& chat = app.chats.front();
		app.settings.execution_hosts.back().runner_version = "updated-helper";
		app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
		if (state == 0) chat.remote_process_exists = true;
		else chat.remote_active_turn_id = "turn-from-before-the-upgrade";
		UAM_ASSERT(!uam::MigrateExecutionRoutingIdentities(app));
		UAM_ASSERT(!chat.routing_identity_current_format);
		UAM_ASSERT(!app.pending_chat_save_at_by_chat_id.contains(chat.id));
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Waiting);
		UAM_ASSERT(app.execution_routing_waits[chat.id].find("SSH settings") == std::string::npos);
		UAM_ASSERT(app.execution_routing_waits[chat.id].find("Routing settings") != std::string::npos);
		ConfirmCurrentRoutingConfiguration(app);
		if (state == 1)
		{
			// A turn that is still running holds the chat; stopping it is the stated way out.
			UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Waiting);
			UAM_ASSERT(app.execution_routing_waits[chat.id].find("Stop the turn") != std::string::npos);
			UAM_ASSERT(app.execution_routing_waits[chat.id].find("SSH settings") == std::string::npos);
			chat.remote_active_turn_id.clear();
			app.execution_routing_retry_at_by_chat_id.clear();
		}
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
		UAM_ASSERT(chat.routing_identity_current_format);
	}
}

UAM_TEST(ExecutionRoutingAdoptedConnectionMakesTheLaunchCheckLookAgain)
{
	TempDir temp("uam-routing-restamp-launch-check");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	ChatSession& chat = app.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	const std::string assigned_connection = chat.routing_assigned_connection_identity;
	// What the launch check remembered for this chat, under the connection it was assigned on.
	app.repository_route_assignments[chat.id] = {{"source", "local", chat.routing_source_directory, "local", {}}, {"destination", "remote", "/mapped/repo", assigned_connection, {}}};
	// A provider-only change keeps it: the checkouts are where they were.
	app.settings.provider_extra_flags = "--changed-default";
	ConfirmCurrentRoutingConfiguration(app);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(app.repository_route_assignments.contains(chat.id));
	app.settings.execution_hosts.back().ssh_alias = "fixture-renamed-alias";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	ConfirmCurrentRoutingConfiguration(app);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	UAM_ASSERT(chat.routing_assigned_connection_identity != assigned_connection);
	UAM_ASSERT(!app.repository_route_assignments.contains(chat.id));
}

UAM_TEST(ExecutionRoutingUpgradeStillAsksAfterARealChange)
{
	for (int change = 0; change < 3; ++change)
	{
		TempDir temp("uam-routing-upgrade-changed");
		uam::AppState app;
		ConfigureRoutingFixture(app, temp.root);
		SaveRoutingFixtureInOldFormat(app);
		ChatSession& chat = app.chats.front();
		const std::string saved_provider = chat.routing_assigned_provider_configuration_identity;
		// 0: the helper was updated, so the old connection identity can no longer vouch for the instructions it covered.
		if (change == 0) app.settings.execution_hosts.back().runner_version = "updated-helper";
		else if (change == 1) app.settings.execution_hosts.back().ssh_alias = "fixture-other-machine";
		else app.settings.provider_extra_flags = "--changed-default";
		app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
		UAM_ASSERT_EQ(uam::MigrateExecutionRoutingIdentities(app), change == 2);
		if (change == 2)
		{
			// The connection half is proven unchanged; the provider half is a real change.
			UAM_ASSERT_EQ(chat.routing_assigned_connection_identity, uam::ExecutionRoutingConnectionIdentity(app.settings.execution_hosts.back()));
			UAM_ASSERT_EQ(chat.routing_assigned_provider_configuration_identity, saved_provider);
		}
		const uam::ExecutionRoutingDecision decision = uam::AdmitExecutionRouting(app, chat);
		UAM_ASSERT_EQ(decision.status, uam::ExecutionRoutingStatus::Waiting);
		UAM_ASSERT_EQ(decision.reason, uam::ExecutionRoutingReason::OwnershipChanged);
		ConfirmCurrentRoutingConfiguration(app);
		UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, chat).status, uam::ExecutionRoutingStatus::Assigned);
	}
}

UAM_TEST(ExecutionRoutingAssignedChatMayTryItsHostAfterAFailedHealthCheck)
{
	TempDir temp("uam-routing-failed-health");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	const ChatSession fresh = app.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	app.settings.execution_hosts.back().runner_status = "error";
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	// New work is still not sent to a host whose last health check failed.
	app.settings.execution_routing.hosts.front().max_active_turns = 2;
	ChatSession next = fresh;
	next.id = "next-chat";
	app.chats.push_back(next);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.back()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(app.chats.back().execution_host_id, std::string("local"));
	// An install fence is not a failed health check and still refuses.
	app.settings.execution_hosts.back().runner_install_unresolved = true;
	app.runtime_cli_versions_by_provider_id.at(CliProviderVersionStateKey("codex-cli", "remote")).execution_host = app.settings.execution_hosts.back();
	app.execution_routing_retry_at_by_chat_id.clear();
	const uam::ExecutionRoutingDecision fenced = uam::AdmitExecutionRouting(app, app.chats.front());
	UAM_ASSERT_EQ(fenced.status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT_EQ(fenced.reason, uam::ExecutionRoutingReason::HostUnavailable);
}

#if UAM_ENABLE_SSH
UAM_TEST(RemoteHostRecoveryRestoresReadyAfterAContactAndBacksOffWhileUnreachable)
{
	TempDir temp("uam-routing-host-recovery");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.settings.execution_hosts.back().runner_status = "error";
	std::shared_ptr<std::atomic<int>> contacts = std::make_shared<std::atomic<int>>(0);
	std::shared_ptr<std::atomic<bool>> reachable = std::make_shared<std::atomic<bool>>(false);
	app.remote_host_probe = [contacts, reachable](const ExecutionHost&, const std::string& session_id, std::stop_token)
	{
		contacts->fetch_add(1);
		return session_id.empty() && reachable->load() ? uam::RemoteHostProbeOutcome::Reachable : uam::RemoteHostProbeOutcome::Unreachable;
	};
	const auto probe = [&app]() -> uam::RemoteHostProbeTask* { const auto found = app.remote_host_probes.find("health:remote"); return found == app.remote_host_probes.end() ? nullptr : found->second.get(); };
	UAM_ASSERT(PollRemoteHostRecoveryUntil(app, [&] { return probe() != nullptr && !probe()->worker && probe()->delay_s > 0.0; }));
	UAM_ASSERT_EQ(app.settings.execution_hosts.back().runner_status, std::string("error"));
	UAM_ASSERT_EQ(contacts->load(), 1);
	// The next contact waits for its delay instead of running on every poll.
	(void)uam::PollRemoteHostRecovery(app);
	UAM_ASSERT(!probe()->worker);
	UAM_ASSERT(probe()->retry_at_s > uam::GetAppTimeSeconds());
	reachable->store(true);
	probe()->retry_at_s = 0.0;
	UAM_ASSERT(PollRemoteHostRecoveryUntil(app, [&] { return app.settings.execution_hosts.back().runner_status == "ready"; }));
	UAM_ASSERT(app.remote_host_health_changed);
	UAM_ASSERT(!app.settings.execution_hosts.back().last_seen_at.empty());
	// A host that is Ready, or held by an install fence, is never contacted from here.
	const int settled = contacts->load();
	app.settings.execution_hosts.back().runner_status = "error";
	app.settings.execution_hosts.back().runner_install_unresolved = true;
	(void)uam::PollRemoteHostRecovery(app);
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	(void)uam::PollRemoteHostRecovery(app);
	UAM_ASSERT_EQ(contacts->load(), settled);
	UAM_ASSERT_EQ(app.settings.execution_hosts.back().runner_status, std::string("error"));
}

UAM_TEST(RemoteHostRecoveryDoesNotLetSessionFlagsOverrideAFailedCheck)
{
	TempDir temp("uam-routing-host-recovery-attached");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.settings.execution_hosts.back().runner_status = "error";
	app.remote_host_probe = [](const ExecutionHost&, const std::string&, std::stop_token) { return uam::RemoteHostProbeOutcome::Unreachable; };
	std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = "attached";
	session->process_execution_host_id = "remote";
	session->running = session->session_ready = true;
	app.acp_sessions.push_back(std::move(session));
	const auto probe = [&app]() -> uam::RemoteHostProbeTask* { const auto found = app.remote_host_probes.find("health:remote"); return found == app.remote_host_probes.end() ? nullptr : found->second.get(); };
	UAM_ASSERT(PollRemoteHostRecoveryUntil(app, [&] { return probe() != nullptr && !probe()->worker && probe()->delay_s > 0.0; }));
	UAM_ASSERT_EQ(app.settings.execution_hosts.back().runner_status, std::string("error"));
	UAM_ASSERT(!app.remote_host_health_changed);
}

UAM_TEST(ExecutionRoutingStartsTheVersionCheckItWaitsOn)
{
	TempDir temp("uam-routing-version-check");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	// Version state is runtime-only: after a restart nothing has checked this provider on this host.
	app.runtime_cli_versions_by_provider_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(app.runtime_cli_version_check_task.running);
	UAM_ASSERT_EQ(app.runtime_cli_version_check_task.execution_host.id, std::string("remote"));
	UAM_ASSERT_EQ(app.runtime_cli_version_provider_id, std::string("codex-cli"));
	const std::string key = CliProviderVersionStateKey("codex-cli", "remote");
	const std::pair<double, double> retry = app.execution_routing_version_check_retry.at(key);
	UAM_ASSERT(retry.first > uam::GetAppTimeSeconds());
	// A background check shows no status text, and a check the user starts meanwhile queues behind it instead of being refused.
	UAM_ASSERT(app.runtime_cli_version_check_background);
	UAM_ASSERT(app.runtime_cli_versions_by_provider_id.at(key).message.empty());
	std::string refusal;
	UAM_ASSERT(ProviderCliCompatibilityService().StartProviderVersionCheck(app, "codex-cli", true, "remote", &refusal));
	UAM_ASSERT(refusal.empty());
	UAM_ASSERT_EQ(app.runtime_cli_version_check_queue.size(), std::size_t(1));
	UAM_ASSERT_EQ(app.runtime_cli_version_check_queue.front().second, std::string("remote"));
	// The user's check shows its waiting status, and is still refused for the reasons it always was.
	UAM_ASSERT(app.runtime_cli_versions_by_provider_id.at(key).message.find("Waiting to check installed") != std::string::npos);
	UAM_ASSERT(!ProviderCliCompatibilityService().StartProviderVersionCheck(app, "unknown-provider", true, "remote", &refusal));
	UAM_ASSERT(!refusal.empty());
	UAM_ASSERT_EQ(app.runtime_cli_version_check_queue.size(), std::size_t(1));
	app.runtime_cli_version_check_queue.clear();
	app.runtime_cli_versions_by_provider_id.at(key).message.clear();
	// A waiting chat asks again only after the delay, not on every admission.
	uam::ResetAsyncCommandTask(app.runtime_cli_version_check_task);
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(!app.runtime_cli_version_check_task.running);
	// A finished check that found an unsupported CLI is remembered: no periodic recheck.
	uam::CliProviderVersionState& unsupported = app.runtime_cli_versions_by_provider_id[key];
	unsupported.provider_id = "codex-cli";
	unsupported.execution_host = app.settings.execution_hosts.back();
	unsupported.checked = true;
	unsupported.installed_version = "0.0.1";
	app.execution_routing_version_check_retry.clear();
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(!app.runtime_cli_version_check_task.running);
	UAM_ASSERT(app.execution_routing_version_check_retry.empty());
	// A check that failed is repeated.
	unsupported.check_error = "Could not check Codex version.";
	app.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(app, app.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(app.runtime_cli_version_check_task.running);
	UAM_ASSERT_EQ(app.runtime_cli_versions_by_provider_id.at(key).message, std::string());
	uam::ResetAsyncCommandTask(app.runtime_cli_version_check_task);
	// A host outside the pool is not checked on routing's behalf.
	uam::AppState excluded;
	ConfigureRoutingFixture(excluded, temp.root / "excluded");
	excluded.runtime_cli_versions_by_provider_id.clear();
	excluded.settings.execution_routing.hosts.front().enabled = false;
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(excluded, excluded.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
	UAM_ASSERT(!excluded.runtime_cli_version_check_task.running);
}

UAM_TEST(ExecutionRoutingRestoredReservationReleasesOnlyWhenTheHelperReportsNoProcess)
{
	TempDir temp("uam-routing-restored-release");
	uam::AppState original;
	ConfigureRoutingFixture(original, temp.root);
	const ChatSession fresh = original.chats.front();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(original, original.chats.front()).status, uam::ExecutionRoutingStatus::Assigned);
	uam::AppState restored;
	ConfigureRoutingFixture(restored, temp.root);
	restored.chats.front() = original.chats.front();
	ChatSession next = fresh;
	next.id = "next-chat";
	restored.chats.push_back(next);
	std::shared_ptr<std::atomic<int>> answer = std::make_shared<std::atomic<int>>(static_cast<int>(uam::RemoteHostProbeOutcome::Unreachable));
	std::shared_ptr<std::mutex> asked_mutex = std::make_shared<std::mutex>();
	std::shared_ptr<std::string> asked = std::make_shared<std::string>();
	restored.remote_host_probe = [answer, asked_mutex, asked](const ExecutionHost&, const std::string& session_id, std::stop_token)
	{
		std::scoped_lock lock(*asked_mutex);
		*asked = session_id;
		return static_cast<uam::RemoteHostProbeOutcome>(answer->load());
	};
	UAM_ASSERT(uam::RestoreExecutionRoutingReservations(restored));
	const std::string chat_id = restored.chats.front().id;
	UAM_ASSERT(restored.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
	UAM_ASSERT_EQ(restored.chats.front().routing_reservation_runner_version, std::string("test-version"));
	// A helper updated since the reservation was made is another service, and an edited alias may be another machine: neither is asked.
	const ExecutionHost at_startup = restored.settings.execution_hosts.back();
	for (int change = 0; change < 2; ++change)
	{
		answer->store(static_cast<int>(uam::RemoteHostProbeOutcome::SessionMissing));
		if (change == 0) restored.settings.execution_hosts.back().runner_version = "updated-helper";
		else restored.settings.execution_hosts.back().ssh_alias = "fixture-other-machine";
		for (int attempt = 0; attempt < 5; ++attempt)
		{
			(void)uam::PollRemoteHostRecovery(restored);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT(restored.remote_host_probes.empty());
		UAM_ASSERT(restored.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
		UAM_ASSERT(restored.chats.front().routing_reservation_pending);
		restored.settings.execution_hosts.back() = at_startup;
	}
	answer->store(static_cast<int>(uam::RemoteHostProbeOutcome::Unreachable));
	// A helper updated before this start: the new helper's service never held the reserved process, however
	// many restarts ago the update was. Data saved without a helper version is treated the same way.
	for (int saved = 0; saved < 2; ++saved)
	{
		uam::AppState later;
		ConfigureRoutingFixture(later, temp.root);
		later.chats.front() = original.chats.front();
		if (saved == 0) later.settings.execution_hosts.back().runner_version = "updated-helper";
		else later.chats.front().routing_reservation_runner_version.clear();
		later.remote_host_probe = [](const ExecutionHost&, const std::string&, std::stop_token) { return uam::RemoteHostProbeOutcome::SessionMissing; };
		UAM_ASSERT(uam::RestoreExecutionRoutingReservations(later));
		UAM_ASSERT(later.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
		for (int attempt = 0; attempt < 5; ++attempt)
		{
			(void)uam::PollRemoteHostRecovery(later);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		UAM_ASSERT(later.remote_host_probes.empty());
		UAM_ASSERT(later.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
		UAM_ASSERT(later.chats.front().routing_reservation_pending);
	}
	const auto probe = [&restored, &chat_id]() -> uam::RemoteHostProbeTask* { const auto found = restored.remote_host_probes.find("owner:" + chat_id); return found == restored.remote_host_probes.end() ? nullptr : found->second.get(); };
	const auto answered = [&] { return probe() != nullptr && !probe()->worker && probe()->delay_s > 0.0; };
	// An unreachable host proves nothing about its processes.
	UAM_ASSERT(PollRemoteHostRecoveryUntil(restored, answered));
	{
		std::scoped_lock lock(*asked_mutex);
		UAM_ASSERT_EQ(*asked, "acp-" + chat_id);
	}
	UAM_ASSERT(restored.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
	UAM_ASSERT(restored.chats.front().routing_reservation_pending);
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Waiting);
	// Neither does a host that answers while the process still exists.
	answer->store(static_cast<int>(uam::RemoteHostProbeOutcome::Reachable));
	probe()->retry_at_s = 0.0;
	probe()->delay_s = 0.0;
	UAM_ASSERT(PollRemoteHostRecoveryUntil(restored, answered));
	UAM_ASSERT(restored.execution_routing_restored_unresolved_chat_ids.contains(chat_id));
	UAM_ASSERT(restored.chats.front().routing_reservation_pending);
	// The helper's own "no such process" releases the reservation and its slot.
	answer->store(static_cast<int>(uam::RemoteHostProbeOutcome::SessionMissing));
	probe()->retry_at_s = 0.0;
	UAM_ASSERT(PollRemoteHostRecoveryUntil(restored, [&] { return !restored.execution_routing_restored_unresolved_chat_ids.contains(chat_id); }));
	UAM_ASSERT(!restored.chats.front().routing_reservation_pending);
	const std::optional<ChatSession> persisted = ChatRepository::LoadLocalChat(restored.data_root, chat_id);
	UAM_ASSERT(persisted.has_value());
	UAM_ASSERT(!persisted->routing_reservation_pending);
	UAM_ASSERT_EQ(persisted->execution_host_id, std::string("remote"));
	restored.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.back()).status, uam::ExecutionRoutingStatus::Assigned);
	restored.execution_routing_retry_at_by_chat_id.clear();
	UAM_ASSERT_EQ(uam::AdmitExecutionRouting(restored, restored.chats.front()).status, uam::ExecutionRoutingStatus::Waiting);
}
#endif

#if UAM_ENABLE_SSH
// Load is read and shown only in builds with SSH.
UAM_TEST(HostLoadPollSamplesRoutedComputersOffTheAppThreadAndKeepsUnknownLoadUnknown)
{
	// Declared before the app, so the sampler threads that read it stop first.
	std::atomic<bool> supported{true};
	TempDir temp("uam-routing-host-load");
	uam::AppState app;
	ConfigureRoutingFixture(app, temp.root);
	app.host_load_reader = [&supported](const ExecutionHost& host)
	{
		return uam::host_load::ReaderFactory([&supported, local = host.id == "local"]
		{
			return uam::host_load::Reader([&supported, local](std::stop_token)
			{
				uam::platform::HostLoad load;
				load.cores = 8;
				load.load_average_1m = 3.04;
				load.memory_available_bytes = 5ull << 30U;
				load.memory_total_bytes = 16ull << 30U;
				if (!local) load.runner_processes = 3;
				if (!local && !supported.load()) return uam::host_load::Reading{uam::host_load::SampleStatus::Unsupported, {}};
				return uam::host_load::Reading{uam::host_load::SampleStatus::Known, load};
			});
		});
	};
	// Admission does not read load yet, so an idle computer, even one turned on for routing, is not sampled.
	const auto settle = [&app](const std::string& id, const std::string& status)
	{
		const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			app.host_load_next_poll_s = 0.0;
			(void)uam::PollHostLoad(app);
			if (uam::HostLoadForFrontend(app)["hosts"][id].value("status", std::string()) == status) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return false;
	};
	(void)uam::PollHostLoad(app);
	UAM_ASSERT_EQ(uam::HostLoadForFrontend(app)["hosts"]["remote"].value("status", std::string()), std::string("notSampled"));
	UAM_ASSERT(!app.host_load_sampler || app.host_load_sampler->Keys().empty());

	// Settings that show load sample every computer.
	uam::RequestHostLoad(app);
	UAM_ASSERT(settle("remote", "known"));
	nlohmann::json state = uam::HostLoadForFrontend(app);
	const nlohmann::json& remote = state["hosts"]["remote"];
	UAM_ASSERT_EQ(remote["cores"], nlohmann::json(8));
	UAM_ASSERT_EQ(remote["loadAverage1m"], nlohmann::json(3.0));
	UAM_ASSERT_EQ(remote["processes"], nlohmann::json(3));
	UAM_ASSERT_EQ(remote["inUse"], nlohmann::json(0));
	UAM_ASSERT_EQ(remote["limit"], nlohmann::json(1));
	UAM_ASSERT(settle("local", "known"));
	UAM_ASSERT_EQ(uam::HostLoadForFrontend(app)["hosts"]["local"]["processes"], nlohmann::json(0));

	// A limit is shown only where admission applies it.
	app.settings.execution_routing.hosts.front().enabled = false;
	app.host_load_next_poll_s = 0.0;
	(void)uam::PollHostLoad(app);
	UAM_ASSERT(uam::HostLoadForFrontend(app)["hosts"]["remote"]["limit"].is_null());
	app.settings.execution_routing.hosts.front().enabled = true;

	// A helper updated to one without host.load is read afresh and reports unknown, never zero.
	supported = false;
	app.settings.execution_hosts.front().runner_version = "older-helper";
	UAM_ASSERT(settle("remote", "unsupported"));
	state = uam::HostLoadForFrontend(app);
	for (const char* figure : {"cores", "loadAverage1m", "cpuPercent", "memoryAvailableBytes", "memoryTotalBytes", "processes"})
		UAM_ASSERT(state["hosts"]["remote"][figure].is_null());
	app.host_load_sampler.reset();
}
#endif
