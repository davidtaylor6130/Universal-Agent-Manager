import { useEffect, useId, useLayoutEffect, useRef, useState, type KeyboardEvent, type MutableRefObject, type ReactNode } from 'react'
import { Check, ChevronDown, ChevronLeft, ChevronRight, ChevronUp, MessageSquare } from 'lucide-react'
import { Button, IconButton, usePresence, FieldError, Tooltip } from '../ui'
import type { AcpPendingUserInput, AcpUserInputAnswers } from '../../store/useAppStore'
import type { AcpSvnPublishCard } from '../../store/cpp/types'
import { SecretRequestCard } from './SecretRequestCard'
import './QuestionInput.css'

type Props = {
    input: AcpPendingUserInput
    onResolve: (requestId: string, answers: AcpUserInputAnswers) => Promise<boolean>
    /** The chat the request belongs to; a secret request submits its value through it. */
    sessionId?: string
    autoOpen?: boolean
    waitIsStale?: boolean
    waitStaleReason?: string
    waitSeconds?: number
    onCancelTurn?: () => void
    onStopRuntime?: () => void
    /** `float`: own card above the composer with its own Submit. `composer`: replaces the composer body; the composer send button submits. */
    variant?: 'float' | 'composer'
    /** Composer variant: the composer form calls this to submit the answers. */
    submitRef?: MutableRefObject<(() => void) | null>
    /** Composer variant: `ready` lets the composer send button submit; `busy` keeps it shown but disabled while answers are in flight. */
    onSubmitStateChange?: (state: QuestionSubmitState) => void
    /** Called once the provider accepts the answers, even if this card has unmounted meanwhile. */
    onAnswered?: () => void
    /** Owner-held answer state, so moving the question between the composer and the floating card keeps drafts, step and an in-flight submit. */
    memory?: QuestionMemory
}
export type QuestionSubmitState = 'incomplete' | 'ready' | 'busy'
type Draft = { choice: number | 'other' | null; selections?: Array<number | 'other'>; text: string }
export type QuestionMemory = { drafts: Record<string, Draft>; step: number; accepted: boolean; inflight?: Promise<boolean>; svnOpened?: number[] }
export const createQuestionMemory = (): QuestionMemory => ({ drafts: {}, step: 0, accepted: false })
type Question = AcpPendingUserInput['questions'][number]

function answerFor(question: Question, draft?: Draft)
{
    if (!draft) return []
    if (question.isMultiple)
    {
        const selections = draft.selections ?? []
        if (selections.includes('other') && !draft.text.trim()) return []
        const answers = question.options.flatMap((option, index) => selections.includes(index) ? [option.label] : [])
        if (selections.includes('other') || question.options.length === 0) answers.push(draft.text.trim())
        return answers.filter(answer => answer.trim())
    }
    const answer = (typeof draft.choice === 'number' ? question.options[draft.choice]?.label ?? '' : draft.text).trim()
    return answer ? [answer] : []
}

/** Keep question drafts scoped to this chat and request while the panel is collapsed. */
export function UserInputInlineCard(props: Props)
{
    // A secret request is never a free-text question, even when its details failed validation.
    if (props.input.secretRequest || props.input.questions[0]?.id === 'secretRequest')
        return <SecretRequestCard key={props.input.requestId} input={props.input} sessionId={props.sessionId} onResolve={props.onResolve} />
    return <QuestionRequest key={`${props.input.requestId}:${props.input.itemId}`} {...props} />
}

/** Grid-rows collapse: the panel stays mounted for its exit, then unmounts (reduced motion and Motion Off unmount at once). */
export function QuestionCollapse({ open, children }: { open: boolean; children: ReactNode }) {
    const { mounted, closing } = usePresence(open)
    const lastChildren = useRef(children)
    if (open) lastChildren.current = children
    if (!mounted) return null
    return <div className="qr-collapse" data-state={closing ? 'closed' : 'open'}>
        <div className="qr-collapse__inner" {...(closing ? { inert: '' } : {})}>{open ? children : lastChildren.current}</div>
    </div>
}

const choiceInputs = (root: Element) => Array.from(root.querySelectorAll<HTMLInputElement>('input[type="radio"], input[type="checkbox"]'))

/** An agent's svn_publish approval sends its commits and SVN path as data; the card lists them as collapsible rows. */
const svnCardFor = (input: AcpPendingUserInput, question?: Question) =>
    question?.id === 'uamTool' && input.svnPublish && input.svnPublish.commits.length > 0 ? input.svnPublish : undefined
const ALLOW = 'Allow'
/** Refuses an MCP server's whole form; no field can use this id. */
const DECLINE: AcpUserInputAnswers = { 'mcp:action': ['Decline'] }

function QuestionRequest({ input, onResolve, sessionId: _sessionId, autoOpen = true, variant = 'float', submitRef, onSubmitStateChange, onAnswered, memory, ...wait }: Props)
{
    const [open, setOpen] = useState(autoOpen)
    const [drafts, setDrafts] = useState<Record<string, Draft>>(() => memory?.drafts ?? {})
    const [step, setStep] = useState(() => memory?.step ?? 0)
    const [submitting, setSubmitting] = useState(() => Boolean(memory?.inflight))
    const [accepted, setAccepted] = useState(() => memory?.accepted ?? false)
    const [declining, setDeclining] = useState(false)
    const [error, setError] = useState('')
    const [restoreFocus, setRestoreFocus] = useState(false)
    const submittingRef = useRef(Boolean(memory?.inflight))
    // Every commit of an SVN Publish card must be opened once before Allow is offered; a single commit starts open.
    const [svnOpened, setSvnOpened] = useState<number[]>(() => memory?.svnOpened ?? (svnCardFor(input, input.questions[0])?.commits.length === 1 ? [0] : []))
    useEffect(() => { if (memory) { memory.drafts = drafts; memory.step = step; memory.svnOpened = svnOpened } }, [memory, drafts, step, svnOpened])
    const triggerRef = useRef<HTMLButtonElement>(null)
    const panelRef = useRef<HTMLElement>(null)
    const mountedRef = useRef(false)
    useEffect(() => { mountedRef.current = true; return () => { mountedRef.current = false } }, [])
    // The collapse and expand controls are different buttons, so focus moves after the swap renders.
    useLayoutEffect(() => { if (restoreFocus) { triggerRef.current?.focus(); setRestoreFocus(false) } }, [restoreFocus])
    // Replacing the composer drops focus from its textarea; hand it to the first answer instead of the page body, without
    // scrolling: a card that lists everything it asks about (an SVN publish's commits) opens at its question, not its options.
    // An SVN Publish card that still has commits to open starts on its first commit row.
    useEffect(() => {
        if (variant !== 'composer' || (document.activeElement && document.activeElement !== document.body)) return
        panelRef.current?.querySelector<HTMLElement>('fieldset [data-svn-commit-toggle][aria-expanded="false"], fieldset input:not(:disabled)')?.focus({ preventScroll: true })
    }, [variant])
    const pending = !input.status || input.status === 'pending'
    const busy = submitting || !pending
    const current = Math.min(step, Math.max(0, input.questions.length - 1))
    const question = input.questions[current]
    const svnCard = svnCardFor(input, question)
    const svnLocked = Boolean(svnCard && svnOpened.length < svnCard.commits.length)
    const close = (focusTrigger = true) => { setOpen(false); setRestoreFocus(focusTrigger) }
    const complete = input.questions.length > 0 && input.questions.every(item => answerFor(item, drafts[item.id]).length > 0)
        && !(svnLocked && question && answerFor(question, drafts[question.id])[0] === ALLOW)
    const answered = question ? answerFor(question, drafts[question.id]).length > 0 : false
    const last = current >= input.questions.length - 1
    // Every card instance for this request awaits the same submit, so a remount mid-submit stays busy and cannot send twice.
    const settle = async (request: Promise<boolean>) => {
        let resolved = false
        try {
            resolved = await request
            if (resolved) { if (memory) { memory.accepted = true; memory.drafts = {} } onAnswered?.() }
            if (!mountedRef.current) return
            if (resolved) { setAccepted(true); setDrafts({}); close(false) }
            else setError('The provider did not accept the answers. Try again.')
        } catch {
            if (!mountedRef.current) return
            setError('Could not submit the answers. Try again.')
        } finally {
            if (memory?.inflight === request) memory.inflight = undefined
            if (!resolved && mountedRef.current) { submittingRef.current = false; setSubmitting(false) }
        }
    }
    const send = async (answers: AcpUserInputAnswers) => {
        if (!pending || submittingRef.current || memory?.inflight) return
        submittingRef.current = true
        setSubmitting(true)
        setDeclining(answers === DECLINE)
        setError('')
        const request = (async () => onResolve(input.requestId, answers))()
        if (memory) memory.inflight = request
        await settle(request)
    }
    const submit = async () => {
        if (complete) await send(Object.fromEntries(input.questions.map(item => [item.id, answerFor(item, drafts[item.id])])))
    }
    // Adopt a submit started by the instance this one replaced. A layout effect runs before the response can settle, and
    // a submit that already failed in between leaves nothing in flight, so the busy state seeded at render is dropped.
    // eslint-disable-next-line react-hooks/exhaustive-deps
    useLayoutEffect(() => {
        if (memory?.inflight) void settle(memory.inflight)
        else if (submittingRef.current) { submittingRef.current = false; setSubmitting(false) }
    }, [])
    const submitState: QuestionSubmitState = busy ? 'busy' : pending && complete && !accepted ? 'ready' : 'incomplete'
    useEffect(() => { onSubmitStateChange?.(submitState) }, [submitState, onSubmitStateChange])
    useEffect(() => {
        if (!submitRef) return
        submitRef.current = () => void submit()
        return () => { submitRef.current = null }
    })
    // Enter advances to the next question, or submits on the last one; it never submits the surrounding composer form.
    const onKeyDown = (event: KeyboardEvent) => {
        if (event.nativeEvent.isComposing || event.altKey || event.ctrlKey || event.metaKey || event.shiftKey) return
        if (event.key !== 'Enter' || !(event.target instanceof HTMLInputElement)) return
        event.preventDefault()
        event.stopPropagation()
        if (!last) { if (answered && !busy) setStep(current + 1) }
        else void submit()
    }
    const status = busy ? declining ? 'Declining…' : 'Submitting answers…' : question?.isMultiple ? `${drafts[question.id]?.selections?.length ?? 0} selected`
        : input.questions.length > 1 ? `Question ${current + 1} of ${input.questions.length}` : ''
    const steps = (input.questions.length > 1 || input.canDecline) && <>
        {input.canDecline && <Tooltip label="Refuse this request without stopping the turn"><Button type="button" variant="ghost" size="sm" disabled={busy} onClick={() => void send(DECLINE)}>Decline</Button></Tooltip>}
        {input.questions.length > 1 && <>
        <Button type="button" variant="ghost" size="sm" leadingIcon={<ChevronLeft size={14} aria-hidden />} disabled={current === 0 || busy} onClick={() => setStep(current - 1)}>Back</Button>
        {!last && <Button type="button" variant={variant === 'composer' ? 'ghost' : 'primary'} size="sm" disabled={busy || !answered} onClick={() => setStep(current + 1)} trailingIcon={<ChevronRight size={14} aria-hidden />}>Next</Button>}
        </>}
    </>
    const body = <QuestionPanel input={input} drafts={drafts} step={current}
        onDraft={(id, draft) => setDrafts(currentDrafts => ({ ...currentDrafts, [id]: draft }))} onPick={() => { if (!last) setStep(current + 1) }} busy={busy} error={error}
        svnCard={svnCard} svnOpened={svnOpened} svnLocked={svnLocked}
        onSvnOpen={index => setSvnOpened(opened => opened.includes(index) ? opened : [...opened, index])} {...wait} />
    const svnPath = svnCard && <>
        <span className="qr-svn-dot" aria-hidden>·</span>
        <code className="qr-svn-path" title={svnCard.svnPath || 'The repository root'}>{svnCard.svnPath || 'repository root'}</code>
    </>

    if (variant === 'composer') return <section ref={panelRef} className="qr-panel" data-variant="composer" aria-label="Answer questions" data-testid="user-input-card" onKeyDown={onKeyDown}>
        <div className="qr-meta">
            <span className="uam-label qr-kicker">{question?.header || 'Question'}</span>
            {svnPath}
            <span className="qr-status" role="status">{status}</span>
            {steps && <span className="qr-actions">{steps}</span>}
        </div>
        {body}
    </section>

    const expanded = open && !accepted
    return <section ref={panelRef} className="qr-panel" data-variant="float" data-open={expanded} aria-label="Answer questions" data-testid="user-input-card" onKeyDown={onKeyDown}>
        <header className="qr-header">
            {accepted ? <Check size={14} aria-hidden className="qr-header__done" /> : <MessageSquare size={14} aria-hidden />}
            <h2>{accepted ? declining ? 'Request declined' : 'Answers submitted' : question?.header || 'Question'}</h2>
            {!accepted && svnPath}
            {!accepted && (expanded
                ? <IconButton ref={triggerRef} size="sm" icon={<ChevronDown size={14} aria-hidden />} label="Collapse questions" tooltip="Hide until you are ready to answer" aria-expanded onClick={() => close()} disabled={!pending} />
                : <Button ref={triggerRef} type="button" variant="ghost" size="sm" aria-expanded={false} onClick={() => setOpen(true)} disabled={!pending} trailingIcon={<ChevronUp size={14} aria-hidden />}>Answer questions</Button>)}
        </header>
        <QuestionCollapse open={expanded}>
            {body}
            <footer className="qr-footer">
                <span className="qr-status" role="status">{status}</span>
                <div className="qr-actions">
                    {steps}
                    {last && <Button type="button" variant="primary" size="sm" disabled={busy || !complete} onClick={() => void submit()}>{busy ? 'Submitting…' : error ? 'Retry submission' : 'Submit answers'}</Button>}
                </div>
            </footer>
        </QuestionCollapse>
    </section>
}

function QuestionPanel({ input, drafts, step, onDraft, onPick, busy, error, svnCard, svnOpened, svnLocked, onSvnOpen, waitIsStale, waitStaleReason, waitSeconds, onCancelTurn, onStopRuntime }: Pick<Props, 'input' | 'waitIsStale' | 'waitStaleReason' | 'waitSeconds' | 'onCancelTurn' | 'onStopRuntime'> & {
    drafts: Record<string, Draft>; step: number; onDraft: (id: string, draft: Draft) => void; onPick: () => void; busy: boolean; error: string
    svnCard?: AcpSvnPublishCard; svnOpened: number[]; svnLocked: boolean; onSvnOpen: (index: number) => void
})
{
    const headingRef = useRef<HTMLLegendElement>(null)
    const textRef = useRef<HTMLInputElement>(null)
    const movingRef = useRef(false)
    const id = useId()
    const question = input.questions[step]
    const draft = drafts[question?.id] ?? { choice: null, text: '' }
    const choose = (choice: Draft['choice']) => {
        if (question.isMultiple && choice !== null)
        {
            const selections = draft.selections ?? []
            const selected = selections.includes(choice)
            onDraft(question.id, { ...draft, selections: selected ? selections.filter(item => item !== choice) : [...selections, choice] })
            if (choice === 'other' && !selected) textRef.current?.focus()
        }
        else
        {
            onDraft(question.id, { ...draft, choice })
            if (choice === 'other') textRef.current?.focus()
        }
    }
    const previousStep = useRef(step)
    useEffect(() => {
        if (previousStep.current !== step) (question?.options.length === 0 ? textRef : headingRef).current?.focus()
        previousStep.current = step
    }, [step, question])
    const otherSelected = question?.isMultiple ? draft.selections?.includes('other') ?? false : draft.choice === 'other'
    const textInput = question && <input ref={textRef} id={`${id}-answer`} className="qr-text-input"
        aria-label={question.options.length ? 'Write your own answer' : question.question || question.header || question.id}
        placeholder={question.isSecret ? 'Type the secret answer' : question.options.length ? 'Type your own answer' : 'Type your answer'}
        type={question.isSecret ? 'password' : 'text'} autoComplete="off" spellCheck={!question.isSecret} value={draft.text}
        onFocus={() => { if (question.options.length && !otherSelected) choose('other') }}
        onChange={event => onDraft(question.id, { ...draft, choice: 'other', selections: question.isMultiple ? [...(draft.selections ?? []).filter(item => item !== 'other'), 'other'] : draft.selections, text: event.target.value })} />
    // An SVN Publish card does not scroll as a whole: only its commit list does, so Allow and Deny always stay in view.
    return <div className="qr-body" aria-busy={busy} data-svn={svnCard ? '' : undefined}>
        {waitIsStale && <div data-testid="stale-wait-warning" className="qr-warning">
            <p>No response for {Math.max(120, waitSeconds ?? 0)}s.{waitStaleReason && <> {waitStaleReason}</>}</p>
            {onCancelTurn && <Button size="sm" disabled={busy} onClick={onCancelTurn}>Cancel turn</Button>}
            {onStopRuntime && <Button size="sm" disabled={busy} onClick={onStopRuntime}>Stop runtime</Button>}
        </div>}
        {question ? <fieldset key={question.id} className={`qr-question${question.isMultiple ? ' qr-multiple' : ''}`} disabled={busy} onKeyDown={event => {
            if (event.altKey || event.ctrlKey || event.metaKey || event.nativeEvent.isComposing) return
            const target = event.target
            const choices = choiceInputs(event.currentTarget)
            const typing = target instanceof HTMLInputElement && !['radio', 'checkbox'].includes(target.type)
            const movable = choices.filter(item => !item.disabled)
            if ((event.key === 'ArrowDown' || event.key === 'ArrowUp') && target instanceof HTMLInputElement && movable.length)
            {
                // Rows move like a radio group (wrapping); single choice selects as it moves, multiple choice only moves focus.
                // A choice held disabled (Allow before every SVN commit is opened) is skipped.
                const from = typing ? movable.findIndex(item => item.dataset.other !== undefined) : movable.indexOf(target)
                if (from < 0) return
                event.preventDefault()
                const next = movable[(from + (event.key === 'ArrowDown' ? 1 : -1) + movable.length) % movable.length]
                next.focus()
                // Moving past an option is not choosing it, so only a click, Space or number key goes to the next question.
                movingRef.current = true
                if (next.type === 'radio' && !next.checked) next.click()
                movingRef.current = false
                return
            }
            // A held number key answers one question, not the ones that follow it.
            if (typing || event.repeat || !/^[1-9]$/.test(event.key)) return
            // Number keys follow the option's state: key 1 does nothing while Allow waits for every SVN commit to be opened.
            const option = choices[Number(event.key) - 1]
            if (option) { event.preventDefault(); if (!option.disabled) { option.focus(); option.click() } }
        }} aria-describedby={svnCard ? `${id}-svn-text` : undefined}>
            {svnCard ? <>
                <legend ref={headingRef} tabIndex={-1}>{svnCard.commits.length === 1 ? '1 commit, one SVN revision.' : `${svnCard.commits.length} commits, one SVN revision each, in this order.`}</legend>
                {/* The native text lists the same commits and path; it stays the accessible description and the fallback. */}
                <span id={`${id}-svn-text`} className="qr-sr-only">{question.question}</span>
                <SvnCommitList id={id} card={svnCard} opened={svnOpened} onOpen={onSvnOpen} />
                <p id={`${id}-svn-progress`} className="qr-svn-progress" role="status">{svnLocked ? `Open every commit to enable Allow (${svnOpened.length} of ${svnCard.commits.length}).` : ''}</p>
            </> : (() => {
                // A multi-line question (such as an SVN Publish card without its commit data) keeps its lines and indents.
                const text = question.question || question.header || 'Your answer'
                return <legend ref={headingRef} tabIndex={-1} className={text.includes('\n') ? 'qr-question-lines' : undefined}>{text}</legend>
            })()}
            {question.isMultiple && question.options.length > 0 && <p className="qr-multiple-hint">Select one or more.</p>}
            {/* The next question takes this one's place, so the second click of a double-click must not answer it. */}
            {question.options.length > 0 && <div className="qr-options" onClickCapture={event => { if (event.detail > 1) { event.preventDefault(); event.stopPropagation() } }}>
                {question.options.map((option, index) => { const locked = svnLocked && option.label === ALLOW; return <label className="qr-option" key={`${index}-${option.label}`}
                    title={locked ? 'Open every commit to enable Allow.' : undefined}>
                    <input type={question.isMultiple ? 'checkbox' : 'radio'} name={`${id}-${question.id}`} disabled={locked || undefined}
                        aria-describedby={locked ? `${id}-svn-progress` : undefined} checked={question.isMultiple ? draft.selections?.includes(index) ?? false : draft.choice === index} onChange={() => choose(index)}
                        onClick={question.isMultiple ? undefined : () => { if (!movingRef.current) onPick() }} />
                    <span className="qr-number" aria-hidden>{index + 1}</span>
                    <span className="qr-option-copy"><span className="qr-option-label">{option.label}</span>{option.description && <small className="qr-option-description">{option.description}</small>}</span>
                    <Check className="qr-selected" size={14} aria-hidden />
                </label> })}
                {question.isOther && <label className="qr-option qr-other">
                    <input type={question.isMultiple ? 'checkbox' : 'radio'} aria-label="Other" data-other="" name={`${id}-${question.id}`} checked={otherSelected} onChange={() => choose('other')} />
                    <span className="qr-number" aria-hidden>{question.options.length + 1}</span>
                    <span className="qr-option-copy qr-text-answer">{textInput}</span>
                    <Check className="qr-selected" size={14} aria-hidden />
                </label>}
            </div>}
            {question.options.length === 0 && <div className="qr-text-answer qr-text-answer--solo">{textInput}</div>}
        </fieldset> : <p>No questions are available.</p>}
        <FieldError className="qr-error">{error}</FieldError>
    </div>
}

/** One row per commit: a disclosure button (chevron, number, subject, file count) that shows every file of the commit. */
function SvnCommitList({ id, card, opened, onOpen }: { id: string; card: AcpSvnPublishCard; opened: number[]; onOpen: (index: number) => void })
{
    const [expanded, setExpanded] = useState<number[]>(() => card.commits.length === 1 ? [0] : [])
    const toggle = (index: number) => {
        setExpanded(current => current.includes(index) ? current.filter(item => item !== index) : [...current, index])
        if (!opened.includes(index)) onOpen(index)
    }
    return <ol className="qr-svn-commits" aria-label="Commits to publish">
        {card.commits.map((commit, index) => {
            const open = expanded.includes(index)
            const filesId = `${id}-svn-files-${index}`
            const count = `${commit.files.length} ${commit.files.length === 1 ? 'file' : 'files'}`
            return <li key={`${index}-${commit.commit}`} className="qr-svn-commit">
                <button type="button" className="qr-svn-commit__toggle" data-svn-commit-toggle="" aria-expanded={open} aria-controls={filesId}
                    title={commit.subject} onClick={() => toggle(index)}>
                    <ChevronRight className="qr-svn-commit__chevron" size={14} aria-hidden />
                    <span className="qr-svn-commit__number">{index + 1}.</span>
                    <span className="qr-svn-commit__subject">{commit.subject || commit.commit.slice(0, 12)}</span>
                    <span className="qr-svn-commit__count">{count}</span>
                </button>
                <ul id={filesId} className="qr-svn-commit__files" hidden={!open} aria-label={`Files in commit ${index + 1}`}>
                    {commit.files.map((file, fileIndex) => <li key={`${fileIndex}-${file}`}>{file}</li>)}
                </ul>
            </li>
        })}
    </ol>
}
