#pragma once

#include "common/state/app_state.h"

#include <nlohmann/json_fwd.hpp>

namespace uam::compute_pools
{
	/// <summary>True while this session's turn is held at a compute pool gate.</summary>
	bool IsWaiting(const AcpSessionState& session, double now_seconds);

	/// <summary>True while host admission holds the start of this session's provider process for a queued turn.</summary>
	bool HostStartHeld(const AcpSessionState& session, double now_seconds);

	/// <summary>True when the current turn is held at a gate, so its prompt has provably not been written to the provider.</summary>
	bool HeldBeforeDelivery(const AcpSessionState& session);

	/// <summary>True while this session's turn holds a slot: running, admitted and not blocked on its own child.</summary>
	bool OccupiesTurnSlot(const AppState& app, const AcpSessionState& session);

	/// <summary>Run anyway for a start, turn or CLI View held for its computer or for the repository check. It applies to that
	/// hold only, and only where the hold offered it; returns false when nothing was waiting.</summary>
	bool RunHeldWorkAnyway(AppState& app, const std::string& chat_id);

	/// <summary>Per-pool running and waiting counts for the settings page.</summary>
	nlohmann::json UsageForFrontend(const AppState& app);
}

namespace uam::acp_detail
{
	/// <summary>
	/// Decides whether a ready turn may be delivered: first host admission for the chat's computer (every chat,
	/// explicit or automatic, user turn or agent), then every matching compute pool. Returns false to hold it;
	/// status_changed reports a visible wait change.
	/// </summary>
	bool AdmitTurnToComputePools(AppState& app, AcpSessionState& session, const ChatSession& chat, bool& status_changed);

	/// <summary>Shows why this session's provider process does not start yet, and gives a sub-agent back the time it waits.</summary>
	void HoldAcpStart(AppState& app, AcpSessionState& session, const std::string& name, std::size_t in_use, std::size_t limit, const std::string& message, bool run_anyway);
	void ClearAcpStartHold(AcpSessionState& session);
	/// <summary>Holds the start behind the repository check when background limits hold that check. A user's own start offers Run anyway.
	/// An empty message ends such a hold.</summary>
	void HoldAcpStartForRepositoryCheck(AppState& app, AcpSessionState& session, const ChatSession& chat, const std::string& message);
}
