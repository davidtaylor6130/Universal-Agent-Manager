import { ArrowUpRight, ClipboardList, Server, ShieldCheck, TerminalSquare, type LucideIcon } from 'lucide-react'
import { CODEX_ENABLED } from '../../config/buildFeatures'
import { useAppStore } from '../../store/useAppStore'
import type { AppState, LinkedSettingsSection } from '../../store/storeTypes'
import { SettingRow, SettingsSection } from '../settings/SettingsPrimitives'
import { Button, Dialog, Notice, Presence } from '../ui'

// Titles match the Settings names of the pages or groups they open, so people can find those pages again.
const NEXT_STEPS: { section: LinkedSettingsSection; title: string; description: string; icon: LucideIcon }[] = [
  { section: 'agents', title: 'Agents', description: 'Helpers with their own instructions and file access.', icon: ClipboardList },
  { section: 'provider-summary', title: 'Providers', description: 'Choose how new chats start in each AI tool.', icon: TerminalSquare },
  { section: 'permission-rules', title: 'Permission rules', description: 'Commands to allow, ask about or block.', icon: ShieldCheck },
  { section: 'central-configuration', title: 'Central setup', description: 'Instructions and skills shared by your AI tools.', icon: Server },
]

/** True while a first run still has to show the guide. */
export const isFirstRunGuideOpen = (state: AppState) => state.gettingStartedView === 'auto' && state.gettingStartedPending

/** Explains what UAM changes, what it leaves alone and where permissions come from. Opens on a first run and from Settings › About. */
export function GettingStartedGuide() {
  const open = useAppStore((state) => state.gettingStartedView === 'open' || isFirstRunGuideOpen(state))
  const close = useAppStore((state) => state.closeGettingStarted)
  const openSettingsSection = useAppStore((state) => state.openSettingsSection)
  const openPage = (section: LinkedSettingsSection) => { openSettingsSection(section); void close() }
  return (
    <Presence open={open}>
      <Dialog
        size="lg"
        title="Getting started"
        description="UAM runs your AI coding tools in one app."
        closeLabel="Close getting started"
        onClose={() => void close()}
        actions={<>
          <span className="mr-auto text-xs" style={{ color: 'var(--text-3)' }}>Open this again from Settings › About.</span>
          <Button variant="primary" onClick={() => void close()}>Got it</Button>
        </>}
      >
        <div className="grid gap-0 text-sm">
          <SettingsSection title="Set up">
            {NEXT_STEPS.map(({ section, title, description, icon: Icon }) => (
              <SettingRow key={section} title={title} description={description} icon={<Icon size={16} aria-hidden />} control={
                <Button size="sm" trailingIcon={<ArrowUpRight size={13} aria-hidden />} aria-label={`Open ${title}`} onClick={() => openPage(section)}>Open</Button>
              } />
            ))}
          </SettingsSection>
          <SettingsSection title="Your settings">
            <p>Each AI tool keeps its own sign-in and settings. Those come first, and UAM does not edit them. What you choose in UAM fills the gaps, for chats in UAM only.</p>
          </SettingsSection>
          <SettingsSection title="Permissions">
            <p>You choose when each chat asks before it acts. An AI tool can also follow rules you saved in it, without asking UAM.</p>
            {CODEX_ENABLED && <Notice tone="warning" title="Codex can run commands you already allowed." dismissible={false}
              actions={<Button size="sm" onClick={() => openPage('permission-rules')}>Learn more</Button>}>
              If you saved a rule for a command in Codex, it can run without asking, even in a chat that should only read. It could change files or use the network.
            </Notice>}
          </SettingsSection>
        </div>
      </Dialog>
    </Presence>
  )
}
