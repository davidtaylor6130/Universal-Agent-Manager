import { forwardRef, useEffect, useState } from 'react'
import { Button, MenuSelect, Presence } from '../ui'
import { applyTypography, DEFAULT_TYPOGRAPHY, MONO_FONTS, SANS_FONTS, useTypographyStore, type TypographyPreferences } from '../../store/typographyStore'
import { NumberField } from './NumberField'
import { SaveButton, SettingRow, SettingsSection } from './SettingsPrimitives'
import { UnsavedChangesDialog } from './UnsavedChangesDialog'
import { useLeaveGuard, type SettingsDraftHandle } from './useLeaveGuard'

export const TypographySettings = forwardRef<SettingsDraftHandle>(function TypographySettings(_props, ref) {
  const saved = useTypographyStore((state) => state.preferences)
  const update = useTypographyStore((state) => state.update)
  const [edits, setEdits] = useState<Partial<TypographyPreferences>>({})
  const draft: TypographyPreferences = { ...saved, ...edits }
  const draftKey = JSON.stringify(draft)
  const dirty = draftKey !== JSON.stringify(saved)
  const [exit, setExit] = useLeaveGuard(ref, dirty, false)
  // An unsaved draft shows on the page itself, like the theme editor; dropping it brings the saved look back.
  useEffect(() => {
    if (!dirty) return
    applyTypography(JSON.parse(draftKey) as TypographyPreferences)
    return () => applyTypography(useTypographyStore.getState().preferences)
  }, [dirty, draftKey])
  const edit = (patch: Partial<TypographyPreferences>) => setEdits((current) => ({ ...current, ...patch }))
  const save = () => { update(draft); setEdits({}) }
  const rows = [
    { id: 'interface', label: 'Chats, settings and workspace lists', fonts: SANS_FONTS, min: 12, max: 20 },
    { id: 'prompt', label: 'Message input', fonts: SANS_FONTS, min: 12, max: 20 },
    { id: 'code', label: 'Code blocks and diffs in messages', fonts: MONO_FONTS, min: 10, max: 18 },
    { id: 'terminal', label: 'CLI fallback terminal', fonts: MONO_FONTS, min: 8, max: 20 },
  ] as const
  return (
    <div className="grid gap-0">
      <SettingsSection title="Fonts and sizes"
        actions={<>
          <Button size="sm" onClick={() => edit(DEFAULT_TYPOGRAPHY)}>Reset typography</Button>
          <Button size="sm" disabled={!dirty} onClick={() => setEdits({})}>Discard</Button>
          <SaveButton saving={false} disabled={!dirty} onClick={save}>Save typography</SaveButton>
        </>}>
        {rows.map((row) => {
          const fontKey = `${row.id}Font` as keyof TypographyPreferences
          const sizeKey = `${row.id}Size` as keyof TypographyPreferences
          const selected = draft[fontKey] as string
          const size = draft[sizeKey] as number
          return (
            <SettingRow key={row.id} title={row.label}
              control={<div className="flex items-center gap-2">
                <div style={{ width: 170 }}>
                  <MenuSelect label={`${row.label} font`} value={selected}
                    options={Object.entries(row.fonts).map(([id, font]) => ({ value: id, label: font.label }))}
                    onChange={(value) => edit({ [fontKey]: value })} />
                </div>
                <div style={{ width: 96 }}>
                  <NumberField label={`${row.label} font size`} value={size} min={row.min} max={row.max} unit="px"
                    onCommit={(value) => edit({ [sizeKey]: value })} />
                </div>
              </div>} />
          )
        })}
      </SettingsSection>
      <Presence open={Boolean(exit)}>{exit && <UnsavedChangesDialog title="Unsaved typography" onStay={() => setExit(null)}
        onDiscard={() => { setEdits({}); setExit(null); exit() }}
        onSave={() => { save(); setExit(null); exit() }} />}</Presence>
    </div>
  )
})
