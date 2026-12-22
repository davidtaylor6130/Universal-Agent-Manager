/**
 * Routes requests through the C++ CefMessageRouter when hosted in CEF.
 * Standalone browser previews receive mock responses.
 */

declare global {
  interface Window {
    cefQuery?: (params: {
      request: string
      onSuccess: (response: string) => void
      onFailure: (errorCode: number, errorMessage: string) => void
    }) => void
    /** C++ → JS push channel. Payload can be JSON string or object. */
    uamPush?: (payload: unknown) => void
  }
}

export function isCefContext(): boolean {
  return typeof window !== 'undefined' && typeof window.cefQuery === 'function'
}

export interface CEFRequest {
  action: string
  payload?: unknown
  requestId?: string
}

export interface CEFResponse<T = unknown> {
  ok: boolean
  data?: T
  error?: string
  /** Native CEF failure code; absent for transport failures. */
  code?: number
  /** A native success body that finished with a caveat, such as a helper installed without confirmed startup. */
  warning?: string
  requestId?: string
}

export function createRequestId(prefix = 'cef'): string {
  const cryptoObj = typeof globalThis !== 'undefined' ? globalThis.crypto : undefined
  if (cryptoObj && typeof cryptoObj.randomUUID === 'function') {
    return cryptoObj.randomUUID()
  }

  return `${prefix}-${Date.now()}-${Math.random().toString(16).slice(2)}`
}

/** A typed secret never reaches a log; every other field stays readable. */
export function redactedEnvelope(envelope: CEFRequest): CEFRequest {
  const payload = envelope.payload
  if (envelope.action !== 'submitSecretRequest' || typeof payload !== 'object' || payload === null || !('value' in payload)) return envelope
  return { ...envelope, payload: { ...payload, value: '[redacted]' } }
}

/**
 * Send a request to the C++ backend.
 * In dev: returns a mock response after a short delay.
 * In production (CEF): delegates to window.cefQuery().
 */
export async function sendToCEF<T = unknown>(
  request: CEFRequest,
  logFailures = true,
): Promise<CEFResponse<T>> {
  const requestId = request.requestId ?? createRequestId()
  const envelope: CEFRequest = { ...request, requestId }

  if (typeof window !== 'undefined' && typeof window.cefQuery === 'function') {
    // Production path — real CEF
    return new Promise<CEFResponse<T>>((resolve) => {
      window.cefQuery!({
        request: JSON.stringify(envelope),
        onSuccess: (response) => {
          try {
            const parsed = JSON.parse(response)
            // C++ handlers return the raw payload as the success body (not wrapped
            // in {ok, data}).  Detect the wrapper format vs raw data: if the parsed
            // object explicitly carries a boolean `ok` field it's already wrapped;
            // otherwise treat the whole object as `data`.
            if (parsed && typeof parsed.ok === 'boolean') {
              resolve({ ...(parsed as CEFResponse<T>), requestId })
            } else {
              resolve({ ok: true, data: parsed as T, requestId })
            }
          } catch {
            // Non-JSON string response
            resolve({ ok: true, data: response as T, requestId })
          }
        },
        onFailure: (code, message) => {
          if (logFailures) console.error(`[CEF] Error ${code}: ${message}`)
          resolve({ ok: false, error: message, code, requestId })
        },
      })
    }).catch((cause: unknown) => {
      const error = cause instanceof Error ? cause.message : 'The CEF request could not be sent.'
      if (logFailures) console.error(`[CEF] Error: ${error}`)
      return { ok: false, error, requestId }
    })
  }

  // Dev/mock path
  const isDev = (import.meta as ImportMeta & { env?: { DEV?: boolean } }).env?.DEV === true
  if (isDev) {
    console.debug('[CEF stub] Request:', redactedEnvelope(envelope))
  }
  await new Promise((r) => setTimeout(r, 80))
  const mock: CEFResponse<T> = { ok: true, data: null as T, requestId }
  if (isDev) {
    console.debug('[CEF stub] Response:', mock)
  }
  return mock
}

/**
 * Bounds the UI wait for a read that is safe to repeat. The native request is not cancelled; a reply
 * arriving after the deadline is ignored. Never use it for actions whose lost acknowledgement would
 * make a retry duplicate work (chat creation, scan start).
 */
export async function boundedRead<T = unknown>(reply: Promise<CEFResponse<T>>, timeoutError: string, timeoutMs = 30_000): Promise<CEFResponse<T>> {
  let deadline: ReturnType<typeof setTimeout> | undefined
  try {
    return await Promise.race([
      reply,
      new Promise<CEFResponse<T>>((resolve) => { deadline = setTimeout(() => resolve({ ok: false, error: timeoutError }), timeoutMs) }),
    ])
  } catch (error) {
    // Only the deadline reports the timeout; a rejected reply keeps its own reason, or none so the caller's fallback shows.
    const reason = error instanceof Error ? error.message : typeof error === 'string' ? error : ''
    return reason ? { ok: false, error: reason } : { ok: false }
  } finally {
    clearTimeout(deadline)
  }
}

export async function sendWhenRemoteStopSettles<T = unknown>(request: CEFRequest): Promise<CEFResponse<T>> {
  const reportFailure = (failure: CEFResponse<T>) => {
    console.error(`[CEF] Error: ${failure.error ?? 'Request failed.'}`)
    return failure
  }
  let response: CEFResponse<T> = { ok: false, error: 'The remote stop timed out.' }
  for (let attempt = 0; attempt < 120; attempt += 1) {
    response = await sendToCEF<T>(request, false)
    if (response.ok) return response
    const error = response.error?.toLowerCase() ?? ''
    if (error.includes('unconfirmed') || error.includes('could not be confirmed')) return reportFailure(response)
    if (!error.includes('remote') || !error.includes('stopping')) return reportFailure(response)
    await new Promise((resolve) => setTimeout(resolve, 250))
  }
  return reportFailure({ ...response, error: 'The remote stop timed out.' })
}
