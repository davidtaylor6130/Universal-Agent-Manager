import { VCS_ADAPTERS_ENABLED } from '../config/buildFeatures'
import type { CEFResponse } from '../ipc/cefBridge'

/** The native status of a request during which the external system it named stopped; every other failure keeps its own. */
const SYSTEM_STOPPED = 502

/** An external version-control system stopped during a request, so what the panel shows of it is no longer known.
 * The message is the plain notice, one line each. */
export class VcsSystemStoppedError extends Error {}

/** The error a failed version-control request throws; only a request that named an external system can report its stop. */
export function vcsRequestError(response: CEFResponse<unknown>, fallback: string, systemId?: string): Error {
  const message = response.error || fallback
  return VCS_ADAPTERS_ENABLED && systemId && response.code === SYSTEM_STOPPED ? new VcsSystemStoppedError(message) : new Error(message)
}
