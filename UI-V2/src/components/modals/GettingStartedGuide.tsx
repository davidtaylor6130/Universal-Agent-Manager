import { ArrowUpRight, ClipboardList, Server, ShieldCheck, TerminalSquare, type LucideIcon } from 'lucide-react'
import { CODEX_ENABLED } from '../../config/buildFeatures'
import { useAppStore } from '../../store/useAppStore'
import type { AppState, LinkedSettingsSection } from '../../store/storeTypes'
import { SettingRow, SettingsSection } from '../settings/SettingsPrimitives'
import { Button, Dialog, Notice, Presence } from '../ui'

// Titles match the Settings names of the pages or groups they open, so people can find those pages again.
const NEXT_STEPS: { section: LinkedSettingsSection; title: string; description: string; icon: LucideIcon }[] = [
  { section: 'agents', title: 'Agents', description: 'Roles with their own instructions and file access.', icon: ClipboardList },
  { section: 'provider-summary', title: 'Providers', description: 'Pick a provider to set how its new chats start.', icon: TerminalSquare },
  { section: 'permission-rules', title: 'Permission rules', description: 'Commands to allow, ask about or block.', icon: ShieldCheck },
  { section: 'central-configuration', title: 'Central setup', description: 'Instructions, skills and agents shared by your providers.', icon: Server },
]

/** True while a first run still has to show the guide. */
export const isFirstRunGuideOpen = (state: AppState) => state.gettingStartedView === 'auto' && state.gettingStartedPending

/** Explains what UAM changes, what it leaves alone and where permissions come from. Opens on a first run and from Settings › About. */
export function GettingStartedGuide() {
  const open = useAppStore((state) => state.gettingStartedView === 'open' || isFirstRunGuideOpen(state))
  const close = useAppStore((state) => state.closeGettingStarted)
  const openSettingsSection = useAppStore((state) => state.openSettingsSection)
  return (
    <Presence open={open}>
      <Dialog
        size="lg"
        title="Getting started"
        description="UAM runs the provider CLIs you already use. Their own settings come first, and UAM fills the gaps."
        closeLabel="Close getting started"
        onClose={() => void close()}
        actions={<>
          <span className="mr-auto text-xs" style={{ color: 'var(--text-3)' }}>Open this again from Settings › About.</span>
          <Button variant="primary" onClick={() => void close()}>Got it</Button>
        </>}
      >
        <div className="grid gap-0 text-sm">
          <SettingsSection title="What UAM leaves alone and what it changes">
            <p>Your sign-ins, settings files and saved rules stay with each provider. UAM does not edit them, and chats in UAM normally follow them.</p>
            <p>The model, permission level, agent and shared setup you choose here apply only to chats run in UAM. Plan and read-only agents also start with tighter limits, which can leave out some provider settings, such as saved approvals.</p>
          </SettingsSection>
          <SettingsSection title="Where permissions come from">
            <p>Each chat’s permission level decides when UAM asks you. Your permission rules can make a command ask or block it at every level except YOLO, which skips them; allow rules only take effect in AI Review. A provider can also act on its own saved rules without asking UAM.</p>
            {CODEX_ENABLED && <Notice tone="warning" title="Saved Codex rules can run commands in read-only modes" dismissible={false}>
              If you saved a rule in Codex that allows a command, Codex can run it without asking and outside its read-only sandbox. This includes Plan, read-only agents and goal reviews, so the command could change files or use the network. Codex keeps these rules in <code>.codex/rules</code>, in your home folder and in projects you trust.
            </Notice>}
          </SettingsSection>
          <SettingsSection title="Set up next">
            {NEXT_STEPS.map(({ section, title, description, icon: Icon }) => (
              <SettingRow key={section} title={title} description={description} icon={<Icon size={16} aria-hidden />} control={
                <Button size="sm" trailingIcon={<ArrowUpRight size={13} aria-hidden />} aria-label={`Open ${title}`} onClick={() => { openSettingsSection(section); void close() }}>Open</Button>
              } />
            ))}
          </SettingsSection>
        </div>
      </Dialog>
    </Presence>
  )
}
