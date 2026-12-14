import { Bot, Box, Code, FlaskConical, Globe, Sparkles, SquareTerminal, Zap, type LucideIcon } from 'lucide-react'

/**
 * The fixed built-in icons a Custom ACP agent can use (#523). The ids match the desktop app's own list; no file or
 * URL icon is ever loaded.
 */
export const CUSTOM_ACP_ICONS: ReadonlyArray<{ id: string; label: string; Icon: LucideIcon }> = [
  { id: 'bot', label: 'Robot', Icon: Bot },
  { id: 'terminal', label: 'Terminal', Icon: SquareTerminal },
  { id: 'sparkles', label: 'Sparkles', Icon: Sparkles },
  { id: 'zap', label: 'Lightning', Icon: Zap },
  { id: 'box', label: 'Box', Icon: Box },
  { id: 'flask', label: 'Flask', Icon: FlaskConical },
  { id: 'code', label: 'Code', Icon: Code },
  { id: 'globe', label: 'Globe', Icon: Globe },
]

/** The icon for `id`, falling back to the robot for anything outside the built-in set. */
export function CustomAcpIcon({ id, size = 14 }: { id: string; size?: number }) {
  const Icon = (CUSTOM_ACP_ICONS.find((icon) => icon.id === id) ?? CUSTOM_ACP_ICONS[0]).Icon
  return <Icon size={size} aria-hidden="true" />
}
