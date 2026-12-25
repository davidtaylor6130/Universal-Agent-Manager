import { applyTypography, useTypographyStore } from './store/typographyStore'
import { lazy, Suspense, useEffect } from 'react'
import { isCefContext } from './ipc/cefBridge'
import { preloadProviderAllowances } from './services/providerAllowances'
import { useAppStore } from './store/useAppStore'
import { installCopySelectionFallback } from './utils/copySelection'
import { trapModalTab } from './utils/modalFocus'
import { useResolvedTheme } from './hooks/useTheme'
import { applyDocumentTheme } from './utils/themeStorage'

const AppShell = lazy(() => import('./components/layout/AppShell').then(({ AppShell }) => ({ default: AppShell })))

export default function App() {
  const typography = useTypographyStore((state) => state.preferences)
  useEffect(() => applyTypography(typography), [typography])
  const theme = useAppStore((s) => s.theme)
  const customThemes = useAppStore((s) => s.customThemes)

  const resolvedTheme = useResolvedTheme(theme, customThemes)

  // Sync data-theme when the selected palette or OS preference changes.
  useEffect(() => {
    applyDocumentTheme(theme, customThemes)
  }, [customThemes, theme, resolvedTheme])

  useEffect(() => installCopySelectionFallback(), [])

  // Warm the independent account cache while the shell loads, without starting any chat.
  useEffect(() => { if (isCefContext()) void preloadProviderAllowances('local') }, [])

  useEffect(() => {
    document.addEventListener('keydown', trapModalTab, true)
    return () => document.removeEventListener('keydown', trapModalTab, true)
  }, [])

  return (
      <Suspense fallback={<div role="status" className="p-4 text-sm">Loading Universal Agent Manager…</div>}>
        <AppShell />
      </Suspense>
  )
}
