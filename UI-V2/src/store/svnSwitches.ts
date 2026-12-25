import { sendToCEF, type CEFResponse } from '../ipc/cefBridge'
import type { SvnBranchContext } from './cpp/types'

export interface SwitchBranchReply { branch: string; pending?: boolean; vcsType?: 'git' | 'svn'; svnContext?: SvnBranchContext }

interface SvnSwitch {
  /** The revision the chat showed when the switch started; its working copy cannot be read until it ends. */
  revision: string
  reply: Promise<CEFResponse<SwitchBranchReply>>
}

/** SVN switches still running, by chat. They can take an hour, so a chat opened again finds its own here and can stop it. */
const running = new Map<string, SvnSwitch>()

export const runningSvnSwitch = (chatId: string): SvnSwitch | undefined => running.get(chatId)

export function startSvnSwitch(chatId: string, revision: string, selection: Record<string, unknown>, requestId: string): Promise<CEFResponse<SwitchBranchReply>> {
  const reply = sendToCEF<SwitchBranchReply>({ action: 'switchChatBranch', payload: { chatId, vcsType: 'svn', ...selection }, requestId })
  const entry = { revision, reply }
  running.set(chatId, entry)
  const end = () => { if (running.get(chatId) === entry) running.delete(chatId) }
  void reply.then(end, end)
  return reply
}

/** Stops a chat's running SVN switch; the switch itself then answers with what the working copy needs. */
export function stopSvnSwitch(chatId: string): void {
  // Native registers a switch whose caller names no request under this id.
  void sendToCEF({ action: 'cancelVcsRequest', payload: { requestId: `switch:${chatId}` } }).catch(() => undefined)
}
