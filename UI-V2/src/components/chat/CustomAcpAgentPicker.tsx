import { sessionById } from '../../utils/sessionIndex'
import { useEffect, useId, useState } from 'react'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore, type AcpBinding } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
import { CUSTOM_ACP_PROVIDER_ID } from '../../utils/providerMetadata'
import { MenuSelect, type MenuSelectOption } from '../ui'
import { CustomAcpIcon } from '../settings/customAcpIcons'
import { CUSTOM_ACP_AGENTS_CHANGED_EVENT, isCustomAcpAgentsView, type CustomAcpAgentView, type CustomAcpAgentsView } from '../settings/CustomAcpAgentSettings'

/** The id of the agent an earlier build's single agent became; started chats that recorded no agent use only it. */
export const MIGRATED_CUSTOM_ACP_AGENT_ID = 'agent-1'

/** Why an agent cannot be used on `executionHostId`, or empty. Custom ACP agents run only on this computer for now. */
export function customAcpHostRefusal(agentName: string, executionHostId: string): string {
  return executionHostId && executionHostId !== 'local' ? `${agentName} runs only on this computer for now.` : ''
}

/**
 * Chooses which Custom ACP agent the active chat uses (#523). The choice is made before the chat starts, because
 * another agent cannot continue this one's session; afterwards it is shown read-only. A chat that has not chosen
 * uses the first agent in Settings.
 */
// Pure, so a build without the Custom ACP agent drops this component entirely.
export const CustomAcpAgentPicker = /* @__PURE__ */ function CustomAcpAgentPicker({ acp, executionHostId, disabled = false }: {
  acp?: AcpBinding
  executionHostId: string
  disabled?: boolean
}) {
  const session = useAppStore((state) => sessionById(state.sessions, state.activeSessionId))
  const messages = useAppStore((state) => state.messages[state.activeSessionId ?? ''])
  const [agents, setAgents] = useState<CustomAcpAgentView[] | null>(null)
  const [sending, setSending] = useState(false)
  const reasonId = useId()

  useEffect(() => {
    let active = true
    const load = () => void sendToCEF<CustomAcpAgentsView>({ action: 'getCustomAcpAgents' }).then((response) => {
      if (active && response.ok && isCustomAcpAgentsView(response.data)) setAgents(response.data.agents)
    })
    load()
    window.addEventListener(CUSTOM_ACP_AGENTS_CHANGED_EVENT, load)
    return () => { active = false; window.removeEventListener(CUSTOM_ACP_AGENTS_CHANGED_EVENT, load) }
  }, [])

  if (!session || !agents) return null
  const started = (session.messageCount ?? 0) > 0 || Boolean(acp?.running)
  // A chat without a recorded agent takes the first one at launch, unless a Custom ACP agent already answered in it:
  // that is an earlier build's chat and continues only with the migrated agent, matching the desktop app. Replies
  // from a provider the chat used before are not such answers.
  const ranBefore = messages?.length
    ? messages.some((message) => message.role === 'assistant' && (!message.providerId || message.providerId === CUSTOM_ACP_PROVIDER_ID))
    : started
  const chosen = session.customAcpAgentId || (ranBefore ? MIGRATED_CUSTOM_ACP_AGENT_ID : agents[0]?.id) || ''
  const chosenAgent = agents.find((agent) => agent.id === chosen)
  const choose = async (agentId: string) => {
    if (agentId === chosen || sending) return
    setSending(true)
    try {
      const response = await sendToCEF({ action: 'setChatCustomAcpAgent', payload: { chatId: session.id, agentId } })
      if (!response.ok) reportAppFailure(response.error || 'The custom ACP agent could not be chosen.', 'The chat keeps its agent.')
    } finally { setSending(false) }
  }
  const options: MenuSelectOption[] = agents.map((agent) => {
    const refusal = customAcpHostRefusal(agent.name, executionHostId)
    return { value: agent.id, label: agent.name, icon: <CustomAcpIcon id={agent.icon} />, description: refusal || (agent.allowed ? undefined : 'Allow its command in Settings first.'), disabled: Boolean(refusal) }
  })
  if (chosen && !chosenAgent) options.push({ value: chosen, label: 'Removed agent', description: 'Start a new chat with another agent.', disabled: true })
  if (options.length === 0) return null
  const lockedReason = !started ? '' : chosen && !chosenAgent ? 'This agent was removed. Start a new chat.' : 'Can’t change once the chat has started.'

  return <>
    <div className="uam-cmenu__setting">
      <span className="flex items-center gap-1"><CustomAcpIcon id={chosenAgent?.icon ?? 'bot'} />ACP agent</span>
      <MenuSelect
        label="Custom ACP agent"
        describedBy={lockedReason ? reasonId : undefined}
        value={chosen}
        options={options}
        onChange={(value) => void choose(value)}
        disabled={disabled || started || sending}
      />
    </div>
    {lockedReason && <p id={reasonId} className="px-2 pb-1 text-[11px]" style={{ color: 'var(--text-3)' }}>{lockedReason}</p>}
  </>
}
