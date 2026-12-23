import { useEffect, useState } from 'react'
import { RefreshCw } from 'lucide-react'
import { COMPUTER_USE_ENABLED, MOBILE_COMPANION_ENABLED } from '../../config/buildFeatures'
import { sendToCEF } from '../../ipc/cefBridge'
import { reportAppFailure, reportAppNotice } from '../../utils/appFailure'
import { Button, IconButton, type StatusTone, Reveal } from '../ui'
import { LoadFailure, SettingRow, SettingsSection, StatusMark } from './SettingsPrimitives'
import './provider-settings.css'

interface PermissionState {
  platform: string
  microphone: string
  speechRecognition: string
  localNetwork: string
}
// Native replies with one check per permission ({ available, error }); older hosts sent plain booleans.
type ComputerPermissionCheck = boolean | { available?: boolean; error?: string }
interface ComputerPermissions {
  screenRecording: ComputerPermissionCheck
  accessibility: ComputerPermissionCheck
  error?: string
}
const isGranted = (check: ComputerPermissionCheck | undefined) => typeof check === 'object' ? check?.available === true : check === true
const labels: Record<string, string> = {
  allowed: 'Allowed', denied: 'Denied', restricted: 'Restricted', not_requested: 'Not requested',
  system_managed: 'Check system settings', unsupported: 'Unavailable',
}

export function PermissionsSettings() {
  const [permissions, setPermissions] = useState<PermissionState | null>(null)
  const [computer, setComputer] = useState<ComputerPermissions | null>(null)
  const [busy, setBusy] = useState(false)
  const [loadError, setLoadError] = useState<{ title: string; detail: string } | null>(null)
  const refresh = async () => {
    setBusy(true)
    let title = 'Permissions were not checked.'
    try {
      const response = await sendToCEF<PermissionState>({ action: 'getAppPermissions' })
      if (!response.ok || !response.data) throw new Error(response.error || 'Permission checks require the desktop app.')
      setPermissions(response.data)
      if (COMPUTER_USE_ENABLED) {
        title = 'Computer Use permissions were not checked.'
        const result = await sendToCEF<ComputerPermissions>({ action: 'checkComputerUsePermissions' })
        if (!result.ok || !result.data) throw new Error(result.error || 'Could not check Computer Use permissions.')
        setComputer(result.data)
        if (result.data.error) reportAppFailure('Could not check permissions.', result.data.error)
      }
      setLoadError(null)
    } catch (error) {
      const detail = error instanceof Error ? error.message : 'Permission checks failed.'
      setLoadError({ title, detail })
      reportAppFailure('Could not check permissions.', detail)
    }
    finally { setBusy(false) }
  }
  useEffect(() => { void refresh() }, [])
  const act = async (permission: string, helper: boolean, request: boolean) => {
    setBusy(true)
    try {
      // The define folds even where this chunk's cycle with the entry keeps the imported constant opaque.
      const response = await sendToCEF({ action: __UAM_FEATURE_COMPUTER_USE__ && helper
        ? request ? 'requestComputerUsePermission' : 'openComputerUseSystemSettings'
        : request ? 'requestAppPermission' : 'openAppPermissionSettings', payload: { permission } })
      if (!response.ok) throw new Error(response.error || 'Could not open permission settings.')
      if (request) reportAppNotice('Answer the system prompt, then refresh.', 'info', { detail: 'If no prompt appears, check system settings.' })
    } catch (error) { reportAppFailure(request ? 'Permission could not be requested.' : 'Could not open permission settings.', error instanceof Error ? error.message : 'Try again.') }
    finally { setBusy(false) }
  }
  const rows = [
    ...(MOBILE_COMPANION_ENABLED ? [{ id: 'localNetwork', label: 'Local network', purpose: 'Phone access', status: permissions?.localNetwork, helper: false }] : []),
    { id: 'microphone', label: 'Microphone', purpose: 'Voice input', status: permissions?.microphone, helper: false },
    { id: 'speechRecognition', label: 'Speech recognition', purpose: 'Apple dictation', status: permissions?.speechRecognition, helper: false },
    ...(COMPUTER_USE_ENABLED ? [
      { id: 'screenRecording', label: 'Screen recording', purpose: 'Computer Use', status: computer ? isGranted(computer.screenRecording) ? 'allowed' : 'denied' : undefined, helper: true },
      { id: 'accessibility', label: 'Accessibility', purpose: 'Computer Use', status: computer ? isGranted(computer.accessibility) ? 'allowed' : 'denied' : undefined, helper: true },
    ] : []),
  ]
  const toneFor = (status?: string): StatusTone => status === 'allowed' ? 'success' : status === 'denied' || status === 'restricted' ? 'error' : status === 'system_managed' ? 'warning' : 'neutral'
  return <div className="grid gap-0">
    <SettingsSection title="App permissions"
      actions={<IconButton size="sm" icon={<RefreshCw size={14} />} label="Refresh" disabled={busy} onClick={() => void refresh()} />}>
      {loadError && <LoadFailure {...loadError} onRetry={refresh} />}
      {rows.map((row) => <SettingRow key={row.id} title={row.label} description={row.purpose}
        status={<span className="uam-prov-status" data-tone={toneFor(row.status)}><StatusMark tone={toneFor(row.status)} label={row.status ? labels[row.status] ?? 'Not checked' : busy ? 'Checking…' : 'Not checked'} /></span>}
        control={<>
          <Button size="sm" variant="ghost" disabled={busy || permissions?.platform !== 'macos'} onClick={() => void act(row.id, row.helper, false)}>System settings</Button>
          <Reveal open={row.status !== 'allowed'}><Button size="sm" variant="secondary" disabled={busy || permissions?.platform !== 'macos' || row.status === 'restricted' || row.status === 'unsupported'} onClick={() => void act(row.id, row.helper, true)}>Request</Button></Reveal>
        </>} />)}
      {MOBILE_COMPANION_ENABLED && <SettingRow title="Local network decision" description="Check the saved choice in System Settings." />}
    </SettingsSection>
  </div>
}
