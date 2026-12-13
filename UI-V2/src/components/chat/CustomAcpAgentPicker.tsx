import { useEffect, useState } from 'react'
import { sendToCEF } from '../../ipc/cefBridge'
import { useAppStore, type AcpBinding } from '../../store/useAppStore'
import { reportAppFailure } from '../../utils/appFailure'
import { MenuSelect, type MenuSelectOption } from '../ui'
import { CustomAcpIcon } from '../settings/customAcpIcons'
import { isCustomAcpAgentsView, type CustomAcpAgentView, type CustomAcpAgentsView } from '../settings/CustomAcpAgentSettings'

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
  const session = useAppStore((state) => state.sessions.find((item) => item.id === state.activeSessionId))
  const [agents, setAgents] = useState<CustomAcpAgentView[] | null>(null)
  const [sending, setSending] = useState(false)

  useEffect(() => {
    let active = true
    void sendToCEF<CustomAcpAgentsView>({ action: 'getCustomAcpAgents' }).then((response) => {
      if (active && response.ok && isCustomAcpAgentsView(response.data)) setAgents(response.data.agents)
    })
    return () => { active = false }
  }, [])

  if (!session || !agents) return null
  const chosen = session.customAcpAgentId || agents[0]?.id || ''
  const chosenAgent = agents.find((agent) => agent.id === chosen)
  const started = (session.messageCount ?? 0) > 0 || Boolean(acp?.running)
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
  if (session.customAcpAgentId && !chosenAgent) options.push({ value: chosen, label: 'Removed agent', description: 'Start a new chat with another agent.', disabled: true })
  if (options.length === 0) return null

  return (
    <div className="uam-cmenu__setting">
      <span className="flex items-center gap-1"><CustomAcpIcon id={chosenAgent?.icon ?? 'bot'} />Agent</span>
      <MenuSelect
        label="Custom ACP agent"
        value={chosen}
        options={options}
        onChange={(value) => void choose(value)}
        disabled={disabled || started || sending}
      />
    </div>
  )
}
