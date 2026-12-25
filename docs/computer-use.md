# Computer use

Computer use lets the selected provider observe and act on an explicitly granted local application window through UAM’s packaged controller, or use an explicitly selected native provider controller. For UAM control, the agent's request to turn it on always waits for the user's explicit Allow or Deny in every permission mode, YOLO included (David's exception to YOLO's no-checks rule, [UAM tool permissions](providers/uam-tools.md#permissions)), and each application then needs the user's own [Allow or Deny](#allowing-each-application) before the agent sees or controls it; subsequent actions stay within the one window granted, and Pause, Stop or disabling the feature revokes further work. Stop cannot retract input already delivered. Provider-native control has its own permission and stop model and must not inherit claims about UAM’s grants. SSH desktop control is outside the current implementation.

The agent names the application it needs. UAM matches that name against applications first, by their own name or identity, and controls only windows that application owns; when no application matches, windows whose title mentions the name are only offered as choices with their application's name, so another application never stands in for the one the user asked for. When the application has several open windows, the agent is given the same kind of exact choices. On macOS UAM opens an installed application that has no window. On Windows it cannot open applications yet, so the agent is told to ask the user to open it.

## Pausing, resuming and the action history

While Computer Use is on through UAM's own controller, a **Computer use** tab sits on the top edge of the composer, to the left of any Question, Editing or side-chat tab. It holds the Pause button (only its icon in a narrow chat, with the name in its tooltip) and the history button, and it goes when Computer Use is off. The Computer chip in the bottom bar only shows that Computer Use is on and turns it off; it looks the same while paused. Pausing takes effect before the agent's next action; input already sent cannot be taken back. The tab then says **Computer use paused** and the button becomes Resume. A paused chat keeps its window and the applications the user allowed, and can also be paused before the agent has chosen a window. The agent is told to wait: its next look at the window waits up to 45 seconds for the user, then it may ask again, and it needs a fresh view before acting. An open question about an application closes on a pause and is asked again after resuming. Pause and Resume never turn Computer Use on; if control has already ended, UAM says so. A pause or resume that fails names its reason in the notification.

Computer use history, beside the Pause button in the tab, lists what the agent did in that chat, newest first: each look, click, scroll, key press and wait with its time and result, which applications were asked about, allowed or denied, and when and why control ended. An unfinished step says what happened, without the instructions UAM gave the agent. Typed text and pressed keys are not shown. UAM shows the latest 50 entries. After Computer Use ends the history stays available from the composer's options.

A provider's own controller has its own pause and history, so UAM shows neither for it. Pausing and resuming are only available on the computer, not on the [phone](phone-access.md).

## Scrolling and keys

The agent gives the same instructions on macOS and Windows. A positive vertical scroll moves down the content and a positive horizontal scroll moves right, in pixels; Windows turns them into whole wheel steps of about 100 pixels, at least one. The agent is given the list of keys it can press on that computer. On Windows, Shift is added for a symbol that needs it, and the arrow, Home, End, Page Up, Page Down and Delete keys are the real ones, not the number pad's.

The agent's own cursor shows where it points and clicks. It leaves the screen about five seconds after its last action, and at once when control is paused, stopped or ended or the task's provider exits.

When a window has more controls than UAM lists for the agent, the agent is told that the list is incomplete on both systems.

## Allowing each application

Naming an application in a message says what the task is about; it does not allow the application. The first time the agent wants to use one, the chat shows the same approval card as other UAM requests, with the application's name and identity and the choices Allow and Deny. It appears in every permission mode, YOLO included, in Chat and CLI View, and before UAM opens an application that is not running. No screenshot or on-screen text is returned until the user allows it.

- **Allow** covers that application in that chat until Computer Use is stopped or turned off, or UAM restarts. Computer Use also stops when the window it controls closes. Another application asks again.
- **Deny** holds until the user's next message. The agent is told not to ask again before then, and automatic turns do not reset it.
- **An application saved in [Computer Use settings](settings/computer-use.md)** is already allowed and does not ask, whether or not chats are restricted to the saved applications.

When UAM itself ends control, because the window closed, its application is no longer allowed or a macOS permission is missing, the agent is told that reason, now and on every later try, and that the user must turn Computer Use on again. It is never told that the user stopped it. Turning Computer Use on again lets the agent choose a new window for the same message.

An answer belongs to the application, not to a window title or a running process.

Computer Use works wherever UAM is installed, including a folder whose path has spaces, accents or other non-English characters.

UAM knows an application is part of the task only from messages sent in Chat. In CLI View the agent can use applications named in the last Computer Use message sent from Chat, and submitting new terminal input counts as the next message for a Deny. A message queued before Computer Use was turned on does not reset a Deny; the one after it does.

The card is answered on the computer. The [phone](phone-access.md) shows it with the note to answer there, and UAM refuses an Allow or a Deny sent from the phone.

One tool call waits for the answer for 45 seconds, because several providers end a call after a minute; the agent then calls again to keep the same card open. The card closes when it is answered, when the turn or Computer Use stops, when the user sends another message, or two minutes after the agent stopped waiting. It never counts as an Allow, and an unattended chat holds at most this one card.

- [Provider routing](providers/computer-use.md)
- [Settings](settings/computer-use.md)
- [Engineering and platform reference](reference/computer-use.md)

**Implementation: Partial.** The packaged UAM route exists on macOS and Windows; provider-native Codex is an explicitly selected unprobed preview, while Auto uses UAM. Only application windows can be granted, never a whole display. The Allow or Deny for each application is checked by automated tests with stand-in windows; it still needs acceptance with real applications on macOS and Windows. Screenshots and accessibility data go to the selected provider/model. OS consent and cleanup failures must remain visible.

The UAM helper uses the effective application data root for policy, control/history and its macOS installed-helper cache. Independent storage writers retain a shared profile lease; a stopped folder transfer requires an exclusive writer freeze and refuses a busy helper or uncertain handoff. Even after the manager exits, an active/rolled-back root receipt grants no write admission without its matching final acknowledged bootstrap transaction. A durable root fence precedes staging, and an acknowledged armed-only cancellation refreshes authority for the current root while retaining historical/passive holds. This does not establish shutdown of legacy helpers, and live folder activation stays gated by the [storage agreement](settings/storage.md#application-data-folder).
