import { act, type ReactNode } from 'react'
import { createRoot, type Root } from 'react-dom/client'
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest'
import { sanitizePendingPermission, sanitizePendingUserInput } from '../../store/cpp/sanitizers'
import { SubAgentRunningPanel, MessageFrame, PermissionInlineCard, ToolCallModal, UserInputInlineCard } from './ToolCallViews'
import type { AcpPendingPermission, AcpPendingUserInput } from '../../store/useAppStore'
import { sanitizePendingUserInput } from '../../store/cpp/sanitizers'
import { createQuestionMemory, type QuestionMemory } from './QuestionInput'

(globalThis as typeof globalThis & { IS_REACT_ACT_ENVIRONMENT?: boolean }).IS_REACT_ACT_ENVIRONMENT = true
let root: Root
let host: HTMLDivElement
let previousCef: typeof window.cefQuery
beforeEach(() => {
    vi.stubGlobal('ResizeObserver', class { observe() {} unobserve() {} disconnect() {} })
    previousCef = window.cefQuery
    host = document.createElement('div')
    document.body.appendChild(host)
    root = createRoot(host)
})
afterEach(() => {
    act(() => root.unmount())
    host.remove()
    window.cefQuery = previousCef
    vi.useRealTimers()
    vi.restoreAllMocks()
    vi.unstubAllGlobals()
})
const render = async (node: ReactNode) => { await act(async () => { root.render(node) }) }
const button = (label: string) => {
    const result = Array.from(document.querySelectorAll<HTMLButtonElement>('button')).find(item => item.textContent === label || item.getAttribute('aria-label') === label)
    if (!result) throw new Error(`Missing button: ${label}`)
    return result
}
const click = async (label: string) => { await act(async () => { button(label).click() }) }
const enter = async (value: string) => {
    const input = document.querySelector<HTMLInputElement>('.qr-text-answer input')!
    await act(async () => {
        Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, value)
        input.dispatchEvent(new Event('input', { bubbles: true }))
    })
}
const tool = { id: 'tool-1', title: 'Inspect files', kind: 'shell', status: 'completed', content: '', contentDeferred: true }
const request: AcpPendingUserInput = {
    requestId: 'request-1', itemId: 'input-1', status: 'pending', questions: [
        { id: 'scope', header: 'Scope', question: 'Which scope?', isOther: true, isSecret: false, options: [{ label: 'Focused', description: 'One fix' }, { label: 'Broad', description: 'All changes' }] },
        { id: 'secret', header: 'Secret', question: 'What secret?', isOther: false, isSecret: true, options: [] },
    ],
}

describe('production tool details', () => {
    it('preserves literal escapes and Windows paths in displayed and copied output', async () => {
        const content = String.raw`{"path":"C:\\new\\notes","text":"line\nnext","escape":"\u001b[31m"}`
        const copied: string[] = []
        window.cefQuery = ({ request, onSuccess }) => {
            const call = JSON.parse(request)
            if (call.action === 'writeClipboardText') copied.push(call.payload.text)
            onSuccess('{}')
        }
        await render(<ToolCallModal tool={{ ...tool, content, contentDeferred: false }} chatId="chat-1" onClose={vi.fn()} />)
        // Intended design change: JSON output is shown readable by default; the Raw chip shows the exact text.
        expect(document.querySelector('pre')?.textContent).toContain('path: C:\\new\\notes')
        await click('Raw')
        expect(document.querySelector('pre')?.textContent).toBe(content)
        await click('Copy loaded output')
        expect(copied).toEqual([content])
    })

    it('pages real output, keeps metadata in Details, and copies only loaded text including from Details', async () => {
        const offsets: number[] = []
        const copied: string[] = []
        window.cefQuery = ({ request, onSuccess }) => {
            const call = JSON.parse(request)
            if (call.action === 'writeClipboardText') { copied.push(call.payload.text); onSuccess('{}'); return }
            const offset = call.payload.offset
            offsets.push(offset)
            onSuccess(JSON.stringify(offset === 0
                ? { content: 'first\n', offset: 0, nextOffset: 6, previousOffset: 0, lastOffset: 20, totalBytes: 25, hasPrevious: false, hasMore: true }
                : { content: 'last\n', offset: 20, nextOffset: 25, previousOffset: 6, lastOffset: 20, totalBytes: 25, hasPrevious: true, hasMore: false }))
        }
        await render(<ToolCallModal tool={tool} chatId="chat-1" onClose={vi.fn()} />)
        expect(document.querySelector('[role="tabpanel"]')?.textContent).not.toContain('tool-1')
        expect(document.querySelectorAll('[role="tab"]')).toHaveLength(2)
        await click('Load latest')
        expect(document.querySelector('pre')?.textContent).toContain('14 bytes not loaded')
        await click('Details')
        expect(document.querySelector('[role="tabpanel"]')?.textContent).toContain('tool-1')
        await click('Copy loaded output')
        expect(copied).toEqual(['first\nlast\n'])
        expect(offsets).toEqual([0, Number.MAX_SAFE_INTEGER])
        await click('Output')
        expect(document.querySelector('pre')?.textContent).toContain('first\n')
    })

    it('does not copy load errors or placeholders, and retries the failed page', async () => {
        let attempts = 0
        const writes: string[] = []
        window.cefQuery = ({ request, onSuccess, onFailure }) => {
            const call = JSON.parse(request)
            if (call.action === 'writeClipboardText') { writes.push(call.payload.text); onSuccess('{}'); return }
            if (++attempts === 1) { onFailure(500, 'Output unavailable'); return }
            onSuccess(JSON.stringify({ content: 'recovered', offset: 0, nextOffset: 9, previousOffset: 0, lastOffset: 0, totalBytes: 9, hasPrevious: false, hasMore: false }))
        }
        vi.spyOn(console, 'error').mockImplementation(() => {})
        await render(<ToolCallModal tool={tool} chatId="chat-1" onClose={vi.fn()} />)
        await click('Copy loaded output')
        expect(writes).toEqual([])
        await click('Retry')
        await click('Copy loaded output')
        expect(writes).toEqual(['recovered'])
    })

    it('waits for slow live output before polling again', async () => {
        vi.useFakeTimers()
        const replies: Array<(response: string) => void> = []
        window.cefQuery = ({ onSuccess }) => { replies.push(onSuccess) }
        await render(<ToolCallModal tool={{ ...tool, status: 'running' }} chatId="chat-1" onClose={vi.fn()} />)
        await act(async () => { vi.advanceTimersByTime(4500) })
        expect(replies).toHaveLength(1)
        await act(async () => {
            replies[0](JSON.stringify({ content: 'slow output', offset: 0, nextOffset: 11, previousOffset: 0, lastOffset: 0, totalBytes: 11, hasPrevious: false, hasMore: false }))
        })
        expect(document.querySelector('pre')?.textContent).toBe('slow output')
        await act(async () => { vi.advanceTimersByTime(1500) })
        expect(replies).toHaveLength(2)
    })

    it.each(['completed', 'failed'])('loads final output when a followed tool becomes %s', async (status) => {
        vi.useFakeTimers()
        const replies: Array<(response: string) => void> = []
        window.cefQuery = ({ onSuccess }) => { replies.push(onSuccess) }
        const props = { chatId: 'chat-1', onClose: vi.fn() }
        await render(<ToolCallModal {...props} tool={{ ...tool, status: 'running' }} />)
        await render(<ToolCallModal {...props} tool={{ ...tool, status }} />)
        expect(replies).toHaveLength(2)
        const page = { offset: 0, nextOffset: 5, previousOffset: 0, lastOffset: 0, totalBytes: 5, hasPrevious: false, hasMore: false }
        await act(async () => { replies[1](JSON.stringify({ ...page, content: 'final' })) })
        await act(async () => { replies[0](JSON.stringify({ ...page, content: 'stale' })) })
        expect(document.querySelector('pre')?.textContent).toBe('final')
        await act(async () => { vi.advanceTimersByTime(6000) })
        expect(replies).toHaveLength(2)
    })

    it('follows real live pages, pauses for earlier output, and retains pages after completion', async () => {
        vi.useFakeTimers()
        const offsets: number[] = []
        window.cefQuery = ({ request, onSuccess }) => {
            const offset = JSON.parse(request).payload.offset
            offsets.push(offset)
            onSuccess(JSON.stringify({ content: offset === 0 ? 'start' : 'tail', offset: offset === 0 ? 0 : 5, nextOffset: offset === 0 ? 5 : 9, previousOffset: 0, lastOffset: 5, totalBytes: 9, hasPrevious: offset !== 0, hasMore: offset === 0 }))
        }
        const props = { chatId: 'chat-1', onClose: vi.fn() }
        await render(<ToolCallModal {...props} tool={{ ...tool, status: 'running' }} />)
        await act(async () => { vi.advanceTimersByTime(1500) })
        expect(offsets).toEqual([Number.MAX_SAFE_INTEGER, Number.MAX_SAFE_INTEGER])
        await click('Load earlier')
        await act(async () => { vi.advanceTimersByTime(3000) })
        expect(offsets).toHaveLength(3)
        await render(<ToolCallModal {...props} tool={tool} />)
        expect(document.querySelector('pre')?.textContent).toBe('starttail')
        expect(offsets).toHaveLength(3)
    })

    it('loads only a referenced transcript and preserves interrupted resume and chat callbacks', async () => {
        const calls: string[] = []
        const onOpen = vi.fn()
        window.cefQuery = ({ request, onSuccess }) => {
            const call = JSON.parse(request)
            calls.push(call.action)
            if (call.action === 'resumeAgentRun') { expect(call.payload).toEqual({ runId: 'old-run' }); onSuccess(JSON.stringify({ runId: 'fresh-run' })); return }
            expect(call.payload).toEqual({ chatId: 'chat-1', transcriptChatId: 'child-1' })
            onSuccess(JSON.stringify({ runId: 'old-run', title: 'Agent report', status: 'interrupted', executionCapability: 'local', messages: [{ role: 'assistant', content: 'Actual report' }, { role: 5, content: 'invalid' }] }))
        }
        await render(<ToolCallModal tool={{ ...tool, contentDeferred: false, isSubAgent: true, content: '{"transcriptChatId":"child-1"}' }} chatId="chat-1" onClose={vi.fn()} onOpenSubAgent={onOpen} />)
        expect(calls).toEqual([])
        await click('Transcript')
        await click('View managed agent transcript')
        expect(document.querySelector('[role="tabpanel"]')?.textContent).toContain('Actual report')
        expect(document.querySelector('[role="tabpanel"]')?.textContent).not.toContain('invalid')
        await click('Resume as fresh run')
        await click('Resume as fresh run')
        expect(calls.filter(action => action === 'resumeAgentRun')).toHaveLength(1)
        await click('Details')
        await click('Open chat')
        expect(onOpen).toHaveBeenCalledOnce()
    })

    it('supports tab arrows, traps Tab and restores focus after dismissal', async () => {
        const trigger = document.createElement('button')
        document.body.appendChild(trigger)
        trigger.focus()
        const onClose = vi.fn(() => root.render(null))
        await render(<ToolCallModal tool={{ ...tool, contentDeferred: false }} onClose={onClose} />)
        act(() => button('Output').dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true })))
        expect(document.activeElement).toBe(button('Details'))
        expect(button('Details').getAttribute('aria-selected')).toBe('true')
        const panel = document.querySelector<HTMLElement>('[role="tabpanel"]')!
        panel.focus()
        act(() => panel.dispatchEvent(new KeyboardEvent('keydown', { key: 'Tab', bubbles: true })))
        expect(document.activeElement).toBe(button('Copy loaded output'))
        act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))
        expect(onClose).toHaveBeenCalledOnce()
        expect(document.activeElement).toBe(trigger)
        trigger.remove()
    })

    it('closes once after the exit animation, including when unmounted mid-exit', async () => {
        vi.useFakeTimers()
        vi.stubGlobal('matchMedia', () => ({ matches: false }))
        const onClose = vi.fn()
        await render(<ToolCallModal tool={{ ...tool, contentDeferred: false }} onClose={onClose} />)
        act(() => window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' })))
        await click('Close tool details')
        act(() => { vi.advanceTimersByTime(1000) })
        expect(onClose).toHaveBeenCalledOnce()

        const unmounted = vi.fn()
        await render(<ToolCallModal tool={{ ...tool, id: 'tool-2', contentDeferred: false }} onClose={unmounted} />)
        await click('Close tool details')
        await render(null)
        expect(unmounted).toHaveBeenCalledOnce()
        act(() => { vi.advanceTimersByTime(1000) })
        expect(unmounted).toHaveBeenCalledOnce()
    })

    it('closes immediately with Motion Off instead of waiting for a 0 ms exit animation', async () => {
        vi.stubGlobal('matchMedia', () => ({ matches: false }))
        document.documentElement.setAttribute('data-motion', 'off')
        try {
            const onClose = vi.fn()
            await render(<ToolCallModal tool={{ ...tool, contentDeferred: false }} onClose={onClose} />)
            await click('Close tool details')
            expect(onClose).toHaveBeenCalledOnce()
        } finally {
            document.documentElement.removeAttribute('data-motion')
        }
    })
})

describe('production sequential questions', () => {
    it('submits a text answer with Enter without submitting the surrounding composer form', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const onComposerSubmit = vi.fn(event => event.preventDefault())
        await render(<form onSubmit={onComposerSubmit}><UserInputInlineCard input={{ ...request, questions: [request.questions[1]] }} onResolve={onResolve} /></form>)
        await enter('answer')
        const key = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
        await act(async () => { host.querySelector('.qr-text-answer input')!.dispatchEvent(key) })
        expect(key.defaultPrevented).toBe(true)
        expect(onComposerSubmit).not.toHaveBeenCalled()
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { secret: ['answer'] })
    })

    it('keeps two chat panels local and interactive without grabbing or trapping focus', async () => {
        let finishFirst!: (accepted: boolean) => void
        const firstResolve = vi.fn(() => new Promise<boolean>(done => { finishFirst = done }))
        const secondResolve = vi.fn().mockResolvedValue(true)
        const input = { ...request, questions: [{ ...request.questions[0], isMultiple: true }] }
        await render(<><input aria-label="Other chat composer" /><div data-chat="first"><UserInputInlineCard input={input} onResolve={firstResolve} /></div>
            <div data-chat="second"><UserInputInlineCard input={{ ...input, requestId: 'request-2' }} onResolve={secondResolve} /></div></>)
        const composer = host.querySelector<HTMLInputElement>('input[aria-label="Other chat composer"]')!
        composer.focus()
        await render(<><input aria-label="Other chat composer" /><div data-chat="first"><UserInputInlineCard input={input} onResolve={firstResolve} /></div>
            <div data-chat="second"><UserInputInlineCard input={{ ...input, requestId: 'request-2' }} onResolve={secondResolve} /></div></>)
        expect(document.activeElement).toBe(composer)
        expect(host.querySelectorAll('.qr-panel')).toHaveLength(2)
        expect(document.querySelector('[aria-modal="true"]')).toBeNull()
        const first = host.querySelector('[data-chat="first"]')!
        const second = host.querySelector('[data-chat="second"]')!
        await act(async () => { first.querySelector<HTMLInputElement>('input[type="checkbox"]')!.click() })
        expect(second.querySelector<HTMLInputElement>('input[type="checkbox"]')!.checked).toBe(false)
        await act(async () => { second.querySelectorAll<HTMLInputElement>('input[type="checkbox"]')[1].click() })
        await act(async () => { Array.from(first.querySelectorAll('button')).find(item => item.textContent === 'Submit answers')!.click() })
        expect(firstResolve).toHaveBeenCalledExactlyOnceWith('request-1', { scope: ['Focused'] })
        expect(secondResolve).not.toHaveBeenCalled()
        composer.focus()
        await act(async () => { finishFirst(true) })
        expect(document.activeElement).toBe(composer)
        await act(async () => { Array.from(second.querySelectorAll('button')).find(item => item.textContent === 'Submit answers')!.click() })
        expect(secondResolve).toHaveBeenCalledExactlyOnceWith('request-2', { scope: ['Broad'] })
    })

    it('retains multiple choices and custom text through dismissal and navigation, then submits an array', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const input = sanitizePendingUserInput({ ...request, questions: [{ ...request.questions[0], isMultiple: true }, request.questions[1]] })!
        await render(<UserInputInlineCard input={input} onResolve={onResolve} />)
        const choices = () => document.querySelectorAll<HTMLInputElement>('input[type="checkbox"]')
        expect(choices()).toHaveLength(3)
        expect(button('Next').disabled).toBe(true)
        await act(async () => { choices()[0].click() })
        await act(async () => { choices()[1].click() })
        await enter('  Custom check  ')
        expect(Array.from(choices(), item => item.checked)).toEqual([true, true, true])
        await click('Collapse questions')
        await click('Answer questions')
        expect(Array.from(choices(), item => item.checked)).toEqual([true, true, true])
        await click('Next')
        await enter('secret')
        await click('Back')
        expect(Array.from(choices(), item => item.checked)).toEqual([true, true, true])
        await click('Next')
        await click('Submit answers')
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { scope: ['Focused', 'Broad', 'Custom check'], secret: ['secret'] })
    })

    it('goes to the next question when an answer is chosen, not while the arrow keys move', async () => {
        const question = (id: string) => ({ ...request.questions[0], id, question: `${id}?` })
        await render(<UserInputInlineCard input={{ ...request, questions: [question('first'), question('second'), question('third')] }} onResolve={vi.fn()} />)
        const asked = () => document.querySelector('legend')?.textContent
        const radios = () => document.querySelectorAll<HTMLInputElement>('input[type="radio"]')
        const press = (target: Element, key: string) => act(async () => { target.dispatchEvent(new KeyboardEvent('keydown', { key, bubbles: true })) })
        await press(radios()[0], 'ArrowDown')
        expect([asked(), radios()[1].checked]).toEqual(['first?', true])
        await press(radios()[1], 'Enter')
        expect(asked()).toBe('second?')
        await press(document.querySelector('fieldset')!, '1')
        expect(asked()).toBe('third?')
        // Choosing the same answer again still goes on, Other waits for its text, and the last question waits for Submit.
        await click('Back')
        await act(async () => { radios()[0].click() })
        expect(asked()).toBe('third?')
        await click('Back')
        await act(async () => { radios()[2].click() })
        expect(asked()).toBe('second?')
        await click('Back')
        await act(async () => { radios()[0].click() })
        await enter('Mine')
        await press(document.querySelector('.qr-text-answer input')!, 'Enter')
        await act(async () => { radios()[0].click() })
        expect(asked()).toBe('third?')
    })

    it('answers only one question with a double-click or a held number key', async () => {
        const question = (id: string) => ({ ...request.questions[0], id, question: `${id}?` })
        await render(<UserInputInlineCard input={{ ...request, questions: [question('first'), question('second'), question('third')] }} onResolve={vi.fn()} />)
        const asked = () => document.querySelector('legend')?.textContent
        const clickRow = (detail: number) => act(async () => { document.querySelector('.qr-option')!.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true, detail })) })
        const hold = (repeat: boolean) => act(async () => { document.querySelector('fieldset')!.dispatchEvent(new KeyboardEvent('keydown', { key: '1', repeat, bubbles: true })) })
        await clickRow(1)
        await clickRow(2)
        expect(asked()).toBe('second?')
        expect(document.querySelector('input[type="radio"]:checked')).toBeNull()
        await hold(false)
        await hold(true)
        expect(asked()).toBe('third?')
        expect(document.querySelector('input[type="radio"]:checked')).toBeNull()
    })

    it('toggles multiple choices with number shortcuts and requires text when Other is selected', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        await render(<UserInputInlineCard input={{ ...request, questions: [{ ...request.questions[0], isMultiple: true }] }} onResolve={onResolve} />)
        const press = async (key: string) => { await act(async () => {
            document.querySelector('fieldset')!.dispatchEvent(new KeyboardEvent('keydown', { key, bubbles: true }))
        }) }
        await press('1')
        await press('2')
        await press('1')
        expect(Array.from(document.querySelectorAll<HTMLInputElement>('input[type="checkbox"]'), item => item.checked)).toEqual([false, true, false])
        await press('3')
        expect(button('Submit answers').disabled).toBe(true)
        await enter('  ')
        expect(button('Submit answers').disabled).toBe(true)
        await press('3')
        expect(button('Submit answers').disabled).toBe(false)
        await click('Submit answers')
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { scope: ['Broad'] })
    })

    it('drops the adopted Submitting state when the replaced card\'s submit failed before this card picked it up', async () => {
        // The replaced card's submit is in flight while this card renders, then fails and clears memory.inflight before pickup.
        let reads = 0
        const pendingSubmit = new Promise<boolean>(() => {})
        const memory: QuestionMemory = { ...createQuestionMemory(), get inflight() { return reads++ < 2 ? pendingSubmit : undefined }, set inflight(_) {} }
        const onResolve = vi.fn().mockResolvedValue(true)
        await render(<UserInputInlineCard input={request} onResolve={onResolve} memory={memory} />)
        expect(document.querySelector('fieldset')?.disabled).toBe(false)
        expect(Array.from(document.querySelectorAll('button')).some(item => item.textContent === 'Submitting…')).toBe(false)
    })

    it('accepts a no-options free-text answer without inventing a default', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const input = { ...request, questions: [{ ...request.questions[1], id: 'note', header: 'Note', question: 'Any detail?', isSecret: false }] }
        await render(<UserInputInlineCard input={input} onResolve={onResolve} />)
        expect(document.querySelectorAll('input[type="radio"]')).toHaveLength(0)
        expect(document.querySelector('.qr-text-answer input')?.getAttribute('type')).toBe('text')
        expect(button('Submit answers').disabled).toBe(true)
        await enter('   ')
        expect(button('Submit answers').disabled).toBe(true)
        expect(onResolve).not.toHaveBeenCalled()
        await enter('  Only update the docs  ')
        await click('Submit answers')
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { note: ['Only update the docs'] })
    })

    it('keeps options and custom drafts across navigation/dismissal and retries the real payload once', async () => {
        let resolve!: (accepted: boolean) => void
        const onResolve = vi.fn(() => new Promise<boolean>(done => { resolve = done }))
        await render(<UserInputInlineCard input={request} onResolve={onResolve} />)
        expect(document.querySelector('legend')?.textContent).toBe('Which scope?')
        expect(document.querySelector('.qr-option-description')?.textContent).toBe('One fix')
        expect(document.querySelector('.qr-option-copy .qr-sr-only')).toBeNull()
        expect(button('Next').disabled).toBe(true)
        await enter('  custom scope  ')
        act(() => document.querySelector<HTMLInputElement>('input[type="radio"]')!.click())
        expect(document.querySelector('.qr-text-answer input')?.getAttribute('type')).toBe('password')
        expect(document.activeElement).toBe(document.querySelector('.qr-text-answer input'))
        await enter('  a secret  ')
        await click('Back')
        expect(document.querySelector<HTMLInputElement>('.qr-text-answer input')?.value).toBe('  custom scope  ')
        expect(document.querySelector<HTMLInputElement>('input[type="radio"]')?.checked).toBe(true)
        await click('Collapse questions')
        expect(document.activeElement).toBe(button('Answer questions'))
        await click('Answer questions')
        await click('Next')
        expect(document.querySelector<HTMLInputElement>('.qr-text-answer input')?.value).toBe('  a secret  ')
        await click('Submit answers')
        await click('Submitting…')
        expect(onResolve).toHaveBeenCalledTimes(1)
        expect(onResolve).toHaveBeenLastCalledWith('request-1', { scope: ['Focused'], secret: ['a secret'] })
        expect(button('Back').disabled).toBe(true)
        await act(async () => resolve(false))
        expect(document.querySelector('[role="alert"]')?.textContent).toContain('Try again')
        await click('Retry submission')
        expect(onResolve).toHaveBeenCalledTimes(2)
        await act(async () => resolve(true))
        expect(document.querySelector('.qr-question')).toBeNull()
        expect(document.querySelector('.qr-header h2')?.textContent).toBe('Answers submitted')
    })

    it('clears drafts for a new request with reused question IDs and ignores an old completion', async () => {
        let resolve!: (accepted: boolean) => void
        const onResolve = vi.fn(() => new Promise<boolean>(done => { resolve = done }))
        const input = { ...request, questions: [request.questions[1]] }
        await render(<UserInputInlineCard input={input} onResolve={onResolve} />)
        await enter('old answer')
        await click('Submit answers')
        await render(<UserInputInlineCard input={{ ...input, requestId: 'request-2' }} onResolve={onResolve} />)
        expect(document.querySelector<HTMLInputElement>('.qr-text-answer input')?.value).toBe('')
        await enter('new answer')
        await act(async () => resolve(true))
        expect(document.querySelector<HTMLInputElement>('.qr-text-answer input')?.value).toBe('new answer')
        expect(button('Submit answers').disabled).toBe(false)
    })

    it('collapses the floating card to a pill and expands it again with the draft intact', async () => {
        await render(<UserInputInlineCard input={request} onResolve={vi.fn()} />)
        const panel = () => document.querySelector<HTMLElement>('.qr-panel')!
        expect(panel().dataset.variant).toBe('float')
        act(() => document.querySelector<HTMLInputElement>('input[type="radio"]')!.click())
        await click('Collapse questions')
        expect(panel().dataset.open).toBe('false')
        expect(button('Answer questions').getAttribute('aria-expanded')).toBe('false')
        await click('Answer questions')
        expect(panel().dataset.open).toBe('true')
        await click('Back')
        expect(document.querySelector<HTMLInputElement>('input[type="radio"]')!.checked).toBe(true)
    })

    it('composer variant: no own Submit, focuses the first answer, and submits through the composer', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const onAnswered = vi.fn()
        const states: string[] = []
        const submitRef: { current: (() => void) | null } = { current: null }
        ;(document.activeElement as HTMLElement | null)?.blur()
        await render(<UserInputInlineCard variant="composer" input={{ ...request, questions: [request.questions[0]] }} onResolve={onResolve}
            submitRef={submitRef} onSubmitStateChange={state => states.push(state)} onAnswered={onAnswered} />)
        const radios = () => Array.from(document.querySelectorAll<HTMLInputElement>('input[type="radio"]'))
        expect(document.querySelector('.qr-panel')?.getAttribute('data-variant')).toBe('composer')
        expect(Array.from(document.querySelectorAll('button')).some(item => item.textContent === 'Submit answers')).toBe(false)
        expect(document.activeElement).toBe(radios()[0])
        expect(states.at(-1)).toBe('incomplete')
        const key = async (target: Element, k: string) => { await act(async () => { target.dispatchEvent(new KeyboardEvent('keydown', { key: k, bubbles: true, cancelable: true })) }) }
        // Up from the first row wraps to Other, which hands focus to its text field.
        await key(radios()[0], 'ArrowUp')
        expect(radios()[2].checked).toBe(true)
        expect(document.activeElement).toBe(document.querySelector('.qr-text-answer input'))
        await key(document.activeElement!, 'ArrowUp')
        expect(radios()[1].checked).toBe(true)
        expect(document.activeElement).toBe(radios()[1])
        await key(radios()[1], 'ArrowDown')
        await key(radios()[2], 'ArrowDown')
        expect(radios()[0].checked).toBe(true)
        expect(states.at(-1)).toBe('ready')
        await act(async () => { submitRef.current!() })
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { scope: ['Focused'] })
        expect(onAnswered).toHaveBeenCalledOnce()
    })

    it('Enter on a choice advances to the next question, then submits on the last one', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const input = { ...request, questions: [request.questions[0], { ...request.questions[0], id: 'size', header: 'Size', question: 'How big?' }] }
        await render(<UserInputInlineCard variant="composer" input={input} onResolve={onResolve} />)
        const enterOn = async (target: Element) => { await act(async () => { target.dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })) }) }
        expect(document.querySelector('.qr-status')?.textContent).toBe('Question 1 of 2')
        await enterOn(document.querySelector('input[type="radio"]')!)
        expect(document.querySelector('legend')?.textContent).toBe('Which scope?')
        act(() => document.querySelectorAll<HTMLInputElement>('input[type="radio"]')[1].click())
        await enterOn(document.querySelectorAll('input[type="radio"]')[1])
        expect(document.querySelector('legend')?.textContent).toBe('How big?')
        expect(document.querySelector('.qr-status')?.textContent).toBe('Question 2 of 2')
        act(() => document.querySelector<HTMLInputElement>('input[type="radio"]')!.click())
        await enterOn(document.querySelector('input[type="radio"]')!)
        expect(onResolve).toHaveBeenCalledExactlyOnceWith('request-1', { scope: ['Broad'], size: ['Focused'] })
    })

    it('arrow keys move focus between multiple-choice rows without toggling them', async () => {
        await render(<UserInputInlineCard input={{ ...request, questions: [{ ...request.questions[0], isMultiple: true }] }} onResolve={vi.fn()} />)
        const boxes = () => Array.from(document.querySelectorAll<HTMLInputElement>('input[type="checkbox"]'))
        boxes()[0].focus()
        await act(async () => { boxes()[0].dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true, cancelable: true })) })
        expect(document.activeElement).toBe(boxes()[1])
        expect(boxes().map(item => item.checked)).toEqual([false, false, false])
    })

    it('preserves drafts through thrown submission failures and keeps recovery callbacks', async () => {
        const onCancel = vi.fn()
        const onStop = vi.fn()
        const onResolve = vi.fn().mockRejectedValue(new Error('offline'))
        await render(<UserInputInlineCard input={{ ...request, questions: [request.questions[1]] }} onResolve={onResolve} waitIsStale waitSeconds={150} onCancelTurn={onCancel} onStopRuntime={onStop} />)
        await enter('secret')
        await click('Submit answers')
        expect(document.querySelector('[role="alert"]')?.textContent).toContain('Could not submit')
        await click('Collapse questions')
        await click('Answer questions')
        expect(document.querySelector<HTMLInputElement>('.qr-text-answer input')?.value).toBe('secret')
        await click('Cancel turn')
        await click('Stop runtime')
        expect(onCancel).toHaveBeenCalledOnce()
        expect(onStop).toHaveBeenCalledOnce()
    })
})

it('forwards message props and actions to the approved conversation turn', async () => {
    const onEdit = vi.fn()
    const onNext = vi.fn()
    await render(<MessageFrame role="assistant" assistantLabel="Claude" onEdit={onEdit} streaming branchLabel="Branch" branchNavigation={{ current: 1, total: 2, onPrevious: vi.fn(), onNext }}>Answer body</MessageFrame>)
    expect(document.querySelector('.conversation-turn')?.getAttribute('aria-label')).toBe('Claude')
    expect(document.querySelector('.conversation-turn')?.getAttribute('data-streaming')).toBe('true')
    expect(document.querySelector('button[aria-label="Copy message"]')).toBeNull()
    await render(<MessageFrame role="assistant" assistantLabel="Claude" onEdit={onEdit} branchLabel="Branch" branchNavigation={{ current: 1, total: 2, onPrevious: vi.fn(), onNext }}>Answer body</MessageFrame>)
    expect(document.querySelector('button[aria-label="Copy message"]')).toBeNull()
    await click('Edit message in new branch')
    await click('Next message branch')
    expect(onEdit).toHaveBeenCalledOnce()
    expect(onNext).toHaveBeenCalledOnce()
})


it.each(['failure', 'rejection'])('ignores a stale permission %s while the next response is submitting', async (outcome) => {
    let finishOld: (value: boolean) => void = () => {}
    let rejectOld: (error: Error) => void = () => {}
    let finishNew: (value: boolean) => void = () => {}
    const onResolve = vi.fn()
        .mockImplementationOnce(() => new Promise<boolean>((resolve, reject) => { finishOld = resolve; rejectOld = reject }))
        .mockImplementationOnce(() => new Promise<boolean>(resolve => { finishNew = resolve }))
    const permission: AcpPendingPermission = { requestId: 'old', toolCallId: 'tool', title: 'Approval', kind: 'tool', status: 'pending', content: '', options: [{ id: 'allow', name: 'Allow once', kind: 'allow_once' }] }
    await render(<PermissionInlineCard permission={permission} onResolve={onResolve} />)
    await click('Allow once')
    await render(<PermissionInlineCard permission={{ ...permission, requestId: 'new' }} onResolve={onResolve} />)
    await click('Allow once')
    await act(async () => { if (outcome === 'failure') finishOld(false); else rejectOld(new Error('Old connection failed')) })
    expect(document.querySelector('[role="alert"]')).toBeNull()
    expect(button('Submitting…').disabled).toBe(true)
    await click('Submitting…')
    expect(onResolve).toHaveBeenCalledTimes(2)
    expect(onResolve).toHaveBeenLastCalledWith('new', 'allow')
    await act(async () => { finishNew(false) })
    expect(document.querySelector('[role="alert"]')?.textContent).toContain('Try again')
    expect(button('Allow once').disabled).toBe(false)
})

it('shows the latest subagent activity while its transcript is deferred', async () => {
    await render(<SubAgentRunningPanel tool={{ ...tool, status: 'running', isSubAgent: true, currentActivity: 'Reading package.json' }} onSelectTool={vi.fn()} />)
    expect(host.querySelector('summary')?.textContent).toContain('Reading package.json')
    expect(host.querySelector('details')?.open).toBe(false)
})

describe('multi-line question text', () => {
    it('keeps the lines and indents of a multi-line question, such as an agent Publish card', async () => {
        const question = 'Publish 2 commits to trunk?\n1. Add the parser\n    src/parser.c\n    src/parser.h\n2. Wire it in\n    src/main.c'
        await render(<UserInputInlineCard input={{ ...request, questions: [{ ...request.questions[0], question }] }} onResolve={vi.fn()} />)
        const legend = host.querySelector('legend')!
        expect(legend.textContent).toBe(question)
        expect(legend.classList.contains('qr-question-lines')).toBe(true)
        const css = (await import('node:fs')).readFileSync(`${process.cwd()}/src/components/chat/QuestionInput.css`, 'utf8')
        expect(css).toMatch(/legend\.qr-question-lines\s*\{[^}]*white-space:\s*pre-wrap/)
    })

    it('focuses the first answer without scrolling when the card replaces the composer, so a long card opens at its question', async () => {
        const question = 'Publish 2 commits to trunk?\n1. Add the parser\n    src/parser.c\n2. Wire it in\n    src/main.c'
        ;(document.activeElement as HTMLElement | null)?.blur()
        const focus = vi.spyOn(HTMLElement.prototype, 'focus')
        try {
            await render(<UserInputInlineCard variant="composer" input={{ ...request, questions: [{ ...request.questions[0], question }] }} onResolve={vi.fn()} />)
            const first = host.querySelector<HTMLInputElement>('fieldset input')!
            expect(document.activeElement).toBe(first)
            const call = focus.mock.contexts.findIndex((context) => context === first)
            expect(call).toBeGreaterThanOrEqual(0)
            expect(focus.mock.calls[call][0]).toEqual({ preventScroll: true })
        } finally { focus.mockRestore() }
    })

    it('leaves a single-line question as it was', async () => {
        await render(<UserInputInlineCard input={request} onResolve={vi.fn()} />)
        const legend = host.querySelector('legend')!
        expect(legend.textContent).toBe('Which scope?')
        expect(legend.className).toBe('')
    })
})

describe('SVN Publish approval card', () => {
    const svnQuestion = { id: 'uamTool', header: 'Publish to SVN', question: 'Allow Codex to publish 3 commits to branches/feature-login?\n1. Add login\n    src/login.c', isOther: false, isSecret: false,
        options: [{ label: 'Allow', description: 'Run this tool call once.' }, { label: 'Deny', description: 'Do not run it.' }] }
    const commits = [
        { commit: 'a'.repeat(40), subject: 'Add the login form', files: ['src/login.c', 'src/login.h'] },
        { commit: 'b'.repeat(40), subject: 'Wire the login form into the main window with a long subject that ellipsises', files: Array.from({ length: 40 }, (_, index) => `src/deep/path/file-${index}.c`) },
        { commit: 'c'.repeat(40), subject: 'Tests', files: ['tests/login.c'] },
    ]
    const svnRequest = (count = 3): AcpPendingUserInput => ({ requestId: 'svn-1', itemId: 'svn-item', status: 'pending', questions: [svnQuestion],
        svnPublish: { svnPath: 'branches/feature-login', commits: commits.slice(0, count) } })
    const toggles = () => Array.from(host.querySelectorAll<HTMLButtonElement>('[data-svn-commit-toggle]'))
    const allow = () => host.querySelectorAll<HTMLInputElement>('.qr-option input')[0]
    const deny = () => host.querySelectorAll<HTMLInputElement>('.qr-option input')[1]
    const progress = () => host.querySelector('.qr-svn-progress')!.textContent
    const key = async (target: Element, value: string) => { await act(async () => { target.dispatchEvent(new KeyboardEvent('keydown', { key: value, bubbles: true })) }) }

    it('renders the path chip, the summary line and a disclosure row per commit from the structured data', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={vi.fn()} />)
        expect(host.querySelector('.qr-kicker')!.textContent).toBe('Publish to SVN')
        expect(host.querySelector('.qr-svn-path')!.textContent).toBe('branches/feature-login')
        expect(host.querySelector('legend')!.textContent).toBe('3 commits, one SVN revision each, in this order.')
        // The native text stays as the fieldset's accessible description.
        const fieldset = host.querySelector('fieldset')!
        expect(document.getElementById(fieldset.getAttribute('aria-describedby')!)!.textContent).toBe(svnQuestion.question)
        expect(toggles()).toHaveLength(3)
        const second = toggles()[1]
        expect(second.getAttribute('title')).toBe(commits[1].subject)
        expect(second.querySelector('.qr-svn-commit__number')!.textContent).toBe('2.')
        expect(second.querySelector('.qr-svn-commit__count')!.textContent).toBe('40 files')
        expect(toggles().every(item => item.getAttribute('aria-expanded') === 'false')).toBe(true)
        expect(host.querySelector('.qr-svn-commits')!.closest('fieldset')).toBe(fieldset)
    })

    it('expands a commit to list every file, uncapped, and collapses it again', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={vi.fn()} />)
        const second = toggles()[1]
        const files = document.getElementById(second.getAttribute('aria-controls')!)!
        expect(files.hidden).toBe(true)
        await act(async () => { second.click() })
        expect(second.getAttribute('aria-expanded')).toBe('true')
        expect(files.hidden).toBe(false)
        expect(Array.from(files.querySelectorAll('li')).map(item => item.textContent)).toEqual(commits[1].files)
        await act(async () => { second.click() })
        expect(second.getAttribute('aria-expanded')).toBe('false')
        expect(files.hidden).toBe(true)
        // Native buttons: Enter and Space activate them, so the keyboard reaches the same toggle.
        expect(second.tagName).toBe('BUTTON')
        expect(second.type).toBe('button')
    })

    it('keeps Allow disabled with a live counter until every commit has been opened once; collapsing does not reset it', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const submitRef: { current: (() => void) | null } = { current: null }
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={onResolve} submitRef={submitRef} />)
        expect(allow().disabled).toBe(true)
        expect(deny().disabled).toBe(false)
        expect(progress()).toBe('Open every commit to enable Allow (0 of 3).')
        await act(async () => { toggles()[0].click() })
        expect(progress()).toBe('Open every commit to enable Allow (1 of 3).')
        await act(async () => { toggles()[0].click() })
        expect(progress()).toBe('Open every commit to enable Allow (1 of 3).')
        await act(async () => { toggles()[2].click() })
        expect(progress()).toBe('Open every commit to enable Allow (2 of 3).')
        expect(allow().disabled).toBe(true)
        await act(async () => { toggles()[1].click() })
        expect(progress()).toBe('')
        expect(allow().disabled).toBe(false)
        await act(async () => { allow().click() })
        await act(async () => { submitRef.current?.() })
        expect(onResolve).toHaveBeenCalledWith('svn-1', { uamTool: ['Allow'] })
    })

    it('shows a single commit expanded with Allow enabled straight away', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest(1)} onResolve={vi.fn()} />)
        expect(host.querySelector('legend')!.textContent).toBe('1 commit, one SVN revision.')
        expect(toggles()[0].getAttribute('aria-expanded')).toBe('true')
        expect(document.getElementById(toggles()[0].getAttribute('aria-controls')!)!.hidden).toBe(false)
        expect(allow().disabled).toBe(false)
        expect(progress()).toBe('')
    })

    it('ignores key 1 while Allow is disabled and selects Allow once it is enabled', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest(2)} onResolve={vi.fn()} />)
        await key(toggles()[0], '1')
        expect(allow().checked).toBe(false)
        await act(async () => { toggles()[0].click() })
        await act(async () => { toggles()[1].click() })
        await key(toggles()[1], '1')
        expect(allow().checked).toBe(true)
    })

    it('lets Deny be chosen and submitted at any time, by click or key 2', async () => {
        const onResolve = vi.fn().mockResolvedValue(true)
        const submitRef: { current: (() => void) | null } = { current: null }
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={onResolve} submitRef={submitRef} />)
        await key(toggles()[0], '2')
        expect(deny().checked).toBe(true)
        await act(async () => { submitRef.current?.() })
        expect(onResolve).toHaveBeenCalledWith('svn-1', { uamTool: ['Deny'] })
    })

    it('opens at its header: focus lands on the first unopened commit without scrolling, and the list scrolls in a bounded area', async () => {
        ;(document.activeElement as HTMLElement | null)?.blur()
        const focus = vi.spyOn(HTMLElement.prototype, 'focus')
        try {
            await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={vi.fn()} />)
            expect(document.activeElement).toBe(toggles()[0])
            const call = focus.mock.contexts.findIndex((context) => context === toggles()[0])
            expect(focus.mock.calls[call][0]).toEqual({ preventScroll: true })
        } finally { focus.mockRestore() }
        const css = (await import('node:fs')).readFileSync(`${process.cwd()}/src/components/chat/QuestionInput.css`, 'utf8')
        expect(css).toMatch(/\.qr-svn-commits\s*\{[^}]*max-height:[^}]*overflow-y:\s*auto/)
    })

    it('keeps the structured data through the store sanitizer, whole or not at all', () => {
        const raw = { requestId: 'svn-1', questions: [svnQuestion], svnPublish: { svnPath: 'trunk', commits: [{ commit: 'a1', subject: 'One', files: ['a.txt'] }] } }
        expect(sanitizePendingUserInput(raw)?.svnPublish).toEqual(raw.svnPublish)
        expect(sanitizePendingUserInput({ ...raw, svnPublish: { svnPath: 'trunk', commits: [{ commit: 'a1', subject: 'One', files: [7] }] } })?.svnPublish).toBeUndefined()
        expect(sanitizePendingUserInput({ ...raw, svnPublish: { svnPath: 'trunk', commits: [] } })?.svnPublish).toBeUndefined()
    })

    it('keeps Allow and Deny outside the scrolling region: only the commit list scrolls, the body itself never does', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={vi.fn()} />)
        await act(async () => { toggles()[1].click() })
        const list = host.querySelector('.qr-svn-commits')!
        const options = host.querySelector('.qr-options')!
        const body = host.querySelector('.qr-body')!
        expect(list.contains(options)).toBe(false)
        expect(options.compareDocumentPosition(list) & Node.DOCUMENT_POSITION_PRECEDING).toBeTruthy()
        expect(list.contains(host.querySelector('.qr-svn-progress'))).toBe(false)
        expect(body.hasAttribute('data-svn')).toBe(true)
        const css = (await import('node:fs')).readFileSync(`${process.cwd()}/src/components/chat/QuestionInput.css`, 'utf8')
        expect(css).toMatch(/\.qr-body\[data-svn\]\s*\{[^}]*overflow:\s*hidden/)
        expect(css).toMatch(/\.qr-body\[data-svn\] > \.qr-question\s*\{[^}]*display:\s*contents/)
        expect(css).toMatch(/\.qr-body\[data-svn\] > \.qr-question > \.qr-svn-commits\s*\{[^}]*flex:\s*0 1 auto/)
        expect(css).toMatch(/\.qr-body\[data-svn\] > \*, \.qr-body\[data-svn\] > \.qr-question > \*\s*\{[^}]*flex-shrink:\s*0/)
    })

    it('gives the disabled Allow its reason on hover and to screen readers', async () => {
        await render(<UserInputInlineCard variant="composer" input={svnRequest()} onResolve={vi.fn()} />)
        expect(allow().closest('label')!.getAttribute('title')).toBe('Open every commit to enable Allow.')
        expect(document.getElementById(allow().getAttribute('aria-describedby')!)!.textContent).toBe('Open every commit to enable Allow (0 of 3).')
        for (const item of toggles()) await act(async () => { item.click() })
        expect(allow().closest('label')!.hasAttribute('title')).toBe(false)
        expect(allow().hasAttribute('aria-describedby')).toBe(false)
    })

    it('falls back to the text card when the structured data is missing', async () => {
        await render(<UserInputInlineCard variant="composer" input={{ ...svnRequest(), svnPublish: undefined }} onResolve={vi.fn()} />)
        expect(host.querySelector('legend')!.textContent).toBe(svnQuestion.question)
        expect(toggles()).toHaveLength(0)
        expect(allow().disabled).toBe(false)
    })
})

it('shows MCP tool arguments as rows, keeps nested ones raw, and offers no Cancel beside Deny', async () => {
    const permission = sanitizePendingPermission({ requestId: 'mcp', title: 'MCP tool approval', kind: 'mcpToolCall', status: 'pending', content: 'Allow search?\n\nquery: blue door', summary: 'Allow search?',
        arguments: [{ name: 'query', value: 'blue door', nested: false }, { name: 'filters', value: '{\n  "year": 2026\n}', nested: true }, { name: 'note', value: '', nested: false }],
        options: [{ id: 'accept', name: 'Allow', kind: 'decision' }, { id: 'decline', name: 'Deny', kind: 'decision' }] })!
    await render(<PermissionInlineCard permission={permission} onResolve={vi.fn()} />)
    expect([...host.querySelectorAll('dt')].map(item => item.textContent)).toEqual(['query', 'filters', 'note'])
    const values = [...host.querySelectorAll('dd')]
    expect([values[0].textContent, values[2].textContent]).toEqual(['blue door', '(empty)'])
    const raw = values[1].querySelector('button')!
    expect(raw.getAttribute('aria-expanded')).toBe('false')
    await act(async () => raw.click())
    expect(raw.getAttribute('aria-expanded')).toBe('true')
    expect(values[1].querySelector('pre')?.textContent).toBe('{\n  "year": 2026\n}')
    expect(host.textContent).not.toContain('query: blue door')
    expect([...host.querySelectorAll('button')].map(item => item.textContent)).toEqual(['Raw value', 'Allow', 'Deny'])
    // Arguments that cannot all be shown as rows fall back to the full text.
    expect(sanitizePendingPermission({ ...permission, arguments: [{ name: 'query' }] })?.arguments).toBeUndefined()
})

it.each(['composer', 'float'] as const)('declines a whole MCP form without answering it (%s)', async (variant) => {
    const input = sanitizePendingUserInput({ requestId: 'form', itemId: '', status: 'pending', canDecline: true, questions: [{ id: 'mcp-field:region', header: 'docs', question: 'Region', options: [{ label: 'Europe', description: '' }] }] })!
    const onResolve = vi.fn().mockResolvedValue(true)
    await render(<UserInputInlineCard input={input} variant={variant} onResolve={onResolve} />)
    await click('Decline')
    expect(onResolve).toHaveBeenCalledExactlyOnceWith('form', { 'mcp:action': ['Decline'] })
    await render(<UserInputInlineCard input={{ ...input, requestId: 'other', canDecline: undefined }} variant={variant} onResolve={onResolve} />)
    expect(host.textContent).not.toContain('Decline')
})
