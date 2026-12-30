import {
  lazy,
  Suspense,
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
} from 'react'
import type { Identity } from '@icp-sdk/core/agent'

import {
  createBackend,
  errorText,
  mailbox,
  type Backend,
  type MailboxInfo,
  type Me,
} from './api'
import { createSession, type Session } from './auth'
import { AdminPanel } from './AdminPanel'
import { backgroundOf, useBackgroundChoice, useWallpaper } from './Background'
import { BackgroundDialog } from './BackgroundDialog'
import { SwipeDialog, useSwipes } from './SwipeSettings'
import { AppBar, PageBar, usePhone } from './AppBar'
import { BlockedSenders } from './Blocked'
import { RetentionSettings, useRetention } from './Retention'
import {
  BusyBar,
  BusyNote,
  forgetChanges,
  showOnPage,
  Spinner,
  useChange,
  useSteady,
} from './Busy'
import { CopyButton, IconButton } from './Buttons'
import { claimLink, linkWaits, type LinkResult } from './claim'
import { formatBytes } from './format'
import { FullNotice, warnAgain } from './Full'
import { Icon, type IconName } from './Icon'
import { Compose, type Draft } from './Compose'
import { ExportDialog, useDownload } from './Download'
import { Drawer, focusMenu } from './Drawer'
import { Inbox, isFolder } from './Inbox'
import { Menu } from './Menu'
import { Sent } from './Sent'
import { ReleaseNotice } from './Release'
import { deployment } from './settings'
import { store, stored } from './storage'
import {
  hasDarkTheme,
  resetTheme,
  useDark,
  useThemeChoice,
  type Theme,
} from './theme'
import {
  ToastBar,
  type ShownToast,
  type Toast,
  type ToastAction,
} from './Toast'
import { reload, setUnsaved, useNewerDeployed, VERSION } from './Update'
import { newerRelease } from './version'

// The calendar and its libraries load only when it is opened. When they
// cannot load, as after a new release replaced them, the calendar says so and
// the rest of the webmail stays.
const Calendar = lazy(() =>
  import('./Calendar').then(
    (m) => ({ default: m.Calendar }),
    () => ({ default: CalendarUnavailable })
  )
)

function CalendarUnavailable() {
  return (
    <div className="calendar">
      <p className="error" role="alert">
        The calendar could not load. Reload the webmail to try again.
      </p>
      <div className="toolbar">
        <IconButton
          label="Reload the webmail"
          icon="refresh"
          onClick={reload}
        />
      </div>
    </div>
  )
}

// A mailbox's folders and pages, each with an address of its own
const PAGES = {
  inbox: 'Inbox',
  sent: 'Sent',
  spam: 'Spam',
  trash: 'Trash',
  calendar: 'Calendar',
  blocked: 'Blocked senders',
  retention: 'Retention',
} as const
type Page = keyof typeof PAGES
type View = Page | 'admin'

// Each page's icon, where the ☰ drawer lists it
const PAGE_ICONS: Record<Page, IconName> = {
  inbox: 'inbox',
  sent: 'send',
  spam: 'spam',
  trash: 'trash',
  calendar: 'calendar',
  blocked: 'block',
  retention: 'clock',
}

// The pages in the menu; the rest are the folders and the calendar
const MENU_PAGES: Page[] = ['blocked', 'retention']
const FOLDER_PAGES = (Object.keys(PAGES) as Page[]).filter(
  (page) => !MENU_PAGES.includes(page)
)

// How long a note about what was just done stays shown
const TOAST_MS = 8_000

// How often the person's mailboxes, with their unread counts and usage, are
// fetched again
const MAILBOXES_REFRESH_MS = 30_000

// The mailbox and folder the address names, as #team or #team/sent, so a view
// can be bookmarked or shared
function route(): { local: string | null; view: Page } {
  const [local, folder] = window.location.hash.slice(1).split('/')
  const view = Object.hasOwn(PAGES, folder ?? '') ? (folder as Page) : 'inbox'
  return { local: local || null, view }
}

function hashOf(local: string, view: Page): string {
  return `#${local}${view === 'inbox' ? '' : `/${view}`}`
}

// The mailbox a person last chose, kept in this browser only: without it,
// the first mailbox opens
const remembered = (principal: string) => stored(`mailbox:${principal}`)
const remember = (principal: string, local: string) =>
  store(`mailbox:${principal}`, local)

// Whether the navigation beside the page is folded to its rail of folder
// icons, in this browser: 'yes' once folded by its ‹, else it is open
const FOLDED = 'navigation:folded'

// The light or dark version, as the page's theme is
function Logo({ large = false }: { large?: boolean }) {
  const logo = deployment().brand.logo
  const dark = useDark()
  if (!logo) return null
  return (
    <picture>
      <img
        className={large ? 'logo large' : 'logo'}
        src={dark ? logo.dark : logo.light}
        // In the navigation, which shows no label beside it, the label names a
        // logo that has no alt of its own
        alt={logo.alt || (large ? '' : deployment().brand.label)}
      />
    </picture>
  )
}

function SignIn({
  onSignIn,
  error,
  ended,
  keptDraft,
}: {
  onSignIn: () => Promise<void>
  error: string
  ended: boolean
  keptDraft: boolean
}) {
  const [signingIn, track] = useChange()
  const busy = useSteady(signingIn)
  return (
    <main className="centered">
      <div className="card">
        <Logo large />
        <h1>{deployment().brand.label}</h1>
        <p>{deployment().brand.tagline}</p>
        {ended && (
          <p className="warning" role="status">
            Your sign-in has ended. Please sign in again.
            {keptDraft && ' Your unsent message reopens once you do.'}
          </p>
        )}
        {linkWaits() && (
          <p className="warning" role="status">
            This link makes you the administrator of this mail server. It works
            once. Sign in with the Internet Identity that you will keep using
            here.
          </p>
        )}
        {/* With its text, unlike other buttons: it is the first thing a new
            user meets, and a phone shows no tooltip */}
        <button
          type="button"
          className="text-button primary"
          aria-busy={busy || undefined}
          // Another click while it waits goes through: it opens Internet
          // Identity again when its window is lost behind others
          onClick={() => track(onSignIn())}
        >
          {busy ? <Spinner /> : <Icon name="signIn" />}
          Sign in with Internet Identity
        </button>
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
      </div>
    </main>
  )
}

// A mailbox's address, its domain on a line of its own
function MailboxName({ address }: { address: string }) {
  const at = address.lastIndexOf('@')
  return (
    <span className="mailbox-name">
      <strong>{address.slice(0, at)}</strong>
      <span>{address.slice(at)}</span>
    </span>
  )
}

// The open mailbox, with its unread count and whether another has unread
// mail; it opens the list of the person's mailboxes
function MailboxMenu({
  mailboxes,
  shown,
  current,
  onChoose,
}: {
  mailboxes: MailboxInfo[]
  shown: MailboxInfo
  current: boolean // the page is one of its own, not Admin
  onChoose: (local: string) => void
}) {
  const elsewhere = mailboxes.some((m) => m !== shown && m.unseen > 0n)
  return (
    <Menu
      className="mailboxes"
      label={[
        `Mailbox ${shown.address}`,
        shown.unseen > 0n && `${shown.unseen} unread`,
        elsewhere && 'unread mail in another mailbox',
      ]
        .filter(Boolean)
        .join(', ')}
      button={
        <>
          <Icon name="mail" />
          <MailboxName address={shown.address} />
          {shown.unseen > 0n && (
            <span className="badge">{shown.unseen.toString()}</span>
          )}
          <Icon name="chevronDown" />
          {elsewhere && <span className="unread-elsewhere" />}
        </>
      }
    >
      <ul aria-label="Mailboxes">
        {mailboxes.map((m) => (
          <li key={m.local}>
            <button
              aria-current={m === shown && current}
              title={m.address}
              onClick={() => onChoose(m.local)}
            >
              <Icon name={m === shown ? 'check' : 'mail'} />
              <MailboxName address={m.address} />
              {m.unseen > 0n && (
                <span className="badge" data-testid={`unread-${m.local}`}>
                  {m.unseen.toString()}
                </span>
              )}
            </button>
          </li>
        ))}
      </ul>
    </Menu>
  )
}

// The themes a member chooses from, in the account menu
const THEME_CHOICES: [Theme, IconName, string][] = [
  ['system', 'monitor', 'System'],
  ['light', 'sun', 'Light'],
  ['dark', 'moon', 'Dark'],
]

// What an arrow key does in the theme's options: the next or the one before
const ARROW_STEPS: Record<string, number> = {
  ArrowRight: 1,
  ArrowDown: 1,
  ArrowLeft: -1,
  ArrowUp: -1,
}

// The account, at the foot of the navigation: the address signed in to,
// which opens a menu upward with the mailbox's usage, its export, the
// background and theme, and the release, then Sign out. In the folded rail,
// its initial alone.
function AccountMenu({
  address,
  usage,
  exportBusy,
  onExport,
  onBackground,
  onSwipes,
  theme,
  onTheme,
  onSignOut,
}: {
  address: string
  usage?: string
  exportBusy: boolean
  onExport?: () => void // with a mailbox shown
  onBackground?: () => void // for a member of a mailbox
  onSwipes?: () => void // for a member of a mailbox
  theme: Theme
  onTheme?: (theme: Theme) => void // for a member, with a brand that has a dark theme
  onSignOut: () => void
}) {
  return (
    <div className="navigation-foot">
      <Menu
        className="account"
        label={`Account ${address}`}
        button={
          <>
            <span className="avatar" aria-hidden="true">
              {address.charAt(0).toUpperCase()}
            </span>
            <span className="account-address">{address}</span>
            <Icon name="chevronUp" />
          </>
        }
      >
        <p className="menu-note account-head">{address}</p>
        {usage && (
          <p className="menu-note" data-testid="usage">
            {usage}
          </p>
        )}
        {onExport && (
          <button onClick={onExport} disabled={exportBusy}>
            <Icon name="download" />
            Export mailbox…
          </button>
        )}
        {onBackground && (
          <button onClick={onBackground}>
            <Icon name="image" />
            Background…
          </button>
        )}
        {onSwipes && (
          <button onClick={onSwipes}>
            <Icon name="swipe" />
            Swipe actions…
          </button>
        )}
        {onTheme && (
          // The menu stays open on a choice (Menu.tsx). As a radio group: one
          // tab stop, the option chosen, and the arrow keys choose the next
          <div
            className="theme-choice"
            role="radiogroup"
            aria-label="Theme"
            onKeyDown={(e) => {
              // Held with a modifier, an arrow is the browser's, as Alt+← is Back
              if (e.altKey || e.ctrlKey || e.metaKey || e.shiftKey) return
              const step = ARROW_STEPS[e.key]
              if (!step) return
              e.preventDefault()
              const at = THEME_CHOICES.findIndex(([value]) => value === theme)
              const n = THEME_CHOICES.length
              const next = (at + step + n) % n
              onTheme(THEME_CHOICES[next][0])
              const options = e.currentTarget.querySelectorAll('button')
              options[next]?.focus()
            }}
          >
            {THEME_CHOICES.map(([value, icon, label]) => (
              <button
                key={value}
                role="radio"
                aria-checked={theme === value}
                tabIndex={theme === value ? 0 : -1}
                onClick={() => onTheme(value)}
              >
                <Icon name={icon} />
                {label}
              </button>
            ))}
          </div>
        )}
        <p className="menu-note" data-testid="version">
          Webmail v{VERSION}
        </p>
        <hr />
        <button onClick={onSignOut}>
          <Icon name="signOut" />
          Sign out
        </button>
      </Menu>
    </div>
  )
}

// The one-time link did not work: somebody else may be the administrator
function LinkRefused({ onContinue }: { onContinue: () => void }) {
  return (
    <main className="centered">
      <div className="card" role="alert">
        <h1>This link does not work</h1>
        <p>
          It was used before, is too old, is not complete, or a newer link took
          its place. Ask whoever gave you the link for a new one. If they cannot
          give you one and you did not use it yourself, somebody else may be the
          administrator of this mail server: do not point your domain at it.
        </p>
        <IconButton
          label="Go on to the webmail"
          icon="chevronRight"
          onClick={onContinue}
        />
      </div>
    </main>
  )
}

function NotActivated({ me, onSignOut }: { me: Me; onSignOut: () => void }) {
  const principal = me.principal.toText()
  return (
    <main className="centered">
      <div className="card">
        <h1>Not activated yet</h1>
        <p>
          Send this ID to your administrator. Your mail opens here once they
          give you a mailbox, or add you to one.
        </p>
        <code className="principal" data-testid="principal">
          {principal}
        </code>
        <div className="row">
          <CopyButton variant="primary" label="Copy ID" text={principal} />
          <IconButton label="Sign out" icon="signOut" onClick={onSignOut} />
        </div>
      </div>
    </main>
  )
}

export function App() {
  const [session, setSession] = useState<Session | null>(null)
  const [backend, setBackend] = useState<Backend | null>(null)
  const [me, setMe] = useState<Me | null>(null)
  const [selected, setSelected] = useState<string | null>(() => route().local)
  const [view, setView] = useState<View>(() => route().view)
  const [refresh, setRefresh] = useState(0)
  // Sends made here and its Refresh, for the Sent list alone: other folders
  // keep their pages
  const [sends, setSends] = useState(0)
  const [draft, setDraft] = useState<Draft | null>(null)
  // The navigation: wider than a phone, beside the page, where its ‹ folds it
  // to a rail of folder icons and the rail's › opens it again, as this
  // browser keeps; at phone width the ☰ drawer over the page, which gives way
  // to the panel as the page widens
  const [folded, setFolded] = useState(() => stored(FOLDED) === 'yes')
  const [drawer, setDrawer] = useState(false)
  // Where each page's bar is drawn (AppBar.tsx)
  const [head, setHead] = useState<HTMLElement | null>(null)
  const phone = usePhone()
  const docked = !phone && !folded
  const rail = !phone && folded
  if (drawer && !phone) setDrawer(false)
  // Folded or opened by its toggle, the focus goes to the toggle that takes
  // its place; the focus in a navigation that goes as the window narrows to
  // a phone's, to ☰
  const toggled = useRef(false)
  const wasDocked = useRef(docked)
  useEffect(() => {
    if (toggled.current)
      document.querySelector<HTMLElement>('nav.navigation .fold')?.focus()
    else if (
      wasDocked.current &&
      !docked &&
      document.activeElement === document.body
    )
      focusMenu()
    toggled.current = false
    wasDocked.current = docked
  }, [docked, folded])
  const fold = () => {
    store(FOLDED, folded ? 'no' : 'yes')
    toggled.current = true
    setFolded(!folded)
  }
  const stale = useNewerDeployed()
  const [toast, setToast] = useState<ShownToast | null>(null)
  const toastIds = useRef(0)
  // Under the pointer or holding the focus, the note stays until let go
  const [toastHeld, setToastHeld] = useState(false)
  const [error, setError] = useState('')
  const [loading, setLoading] = useState(true)
  // The sign-in ended while the page was open, which the sign-in page says
  const [ended, setEnded] = useState(false)
  // What became of the one-time link that this page was opened with
  const [link, setLink] = useState<LinkResult>('none')
  // Whose mailbox was shown last, until they sign out: only they get the
  // draft back
  const owner = useRef<string | null>(null)
  // How many sign-ins were begun
  const signIns = useRef(0)
  // A reply for an earlier sign-in must not replace this one's mailboxes
  const latestBackend = useRef<Backend | null>(null)
  // A reload's reply counts only when no later one has been applied: an
  // older one holds older counts
  const reloads = useRef(0)
  const applied = useRef(0)
  const principal = me?.principal.toText()
  // Read once per sign-in: after that, selected names the mailbox shown, so
  // a choice made in another tab does not move this one
  const lastChosen = useMemo(
    () => (principal ? remembered(principal) : null),
    [principal]
  )
  // The chosen mailbox while the person is still a member of it, else the one
  // they chose last in this browser, else their first
  const member = (wanted: string | null) =>
    me?.mailboxes.find((m) => m.local === wanted)
  const shown = member(selected) ?? member(lastChosen) ?? me?.mailboxes[0]
  const local = shown?.local
  const box = useMemo(
    () => (backend && local !== undefined ? mailbox(backend, local) : null),
    [backend, local]
  )
  // Who is no admin any more is back in their mailbox
  const current: View =
    box === null ? 'admin' : view === 'admin' && !me?.is_admin ? 'inbox' : view
  // and stays there if the role comes back, as an admin who had no mailbox
  // stays in Admin once they are a member of one
  useEffect(() => {
    if (!me) return
    if (me.is_admin && me.mailboxes.length === 0) setView('admin')
    if (!me.is_admin) setView((v) => (v === 'admin' ? 'inbox' : v))
  }, [me])
  useEffect(() => {
    if (me) warnAgain(me.principal.toText(), me.mailboxes)
  }, [me])
  const [retention, setRetention] = useRetention(box ?? undefined)
  const download = useDownload(box, shown?.address ?? '', backend)
  // The dialog asked before a download, which names what it holds
  const [exporting, setExporting] = useState(false)
  // The picture behind the panels, which the person chooses for themself
  const [backgroundChoice, chooseBackground] = useBackgroundChoice(backend)
  const back = useWallpaper(backgroundOf(backgroundChoice), phone)
  const [choosingBackground, setChoosingBackground] = useState(false)
  // What a swipe to each side does in a mail list, on a touch screen
  const [swipes, chooseSwipes, swipesRead, readSwipesAgain] = useSwipes(
    backend,
    principal
  )
  const [choosingSwipes, setChoosingSwipes] = useState(false)
  // Light, dark or as the system is set, which the person chooses too
  const [theme, chooseTheme] = useThemeChoice(backend)

  // A reload of the webmail, from the banner of a newer one or the calendar
  // that could not load, asks first while a message is being written or a
  // copy downloading
  const unsaved = draft !== null || download.busy
  useEffect(() => {
    setUnsaved(unsaved)
    return () => setUnsaved(false)
  }, [unsaved])

  // The draft open now, for a send that ends later
  const sendingDraft = useRef(draft)
  useEffect(() => {
    sendingDraft.current = draft
  }, [draft])

  const open = useCallback(async (identity: Identity) => {
    const api = createBackend(identity)
    latestBackend.current = api
    const before = await api.mail_me()
    // The link is for the later sign-in, if there is one
    if (api !== latestBackend.current) return
    const { me: reply, result } = await claimLink(api, before)
    // Not over a sign-out or a later sign-in
    if (api !== latestBackend.current) return
    // With the mailbox, so that no order of sign-ins shows one person's draft
    // to another
    const who = reply.principal.toText()
    if (owner.current !== null && owner.current !== who) {
      setDraft(null)
      setSelected(null)
      setView('inbox')
    }
    owner.current = who
    setEnded(false)
    // A sign-in or sign-out before this one may still be under way
    forgetChanges()
    setLink(result)
    setMe(reply)
    setBackend(api)
  }, [])

  // Ends the session's calls too: a late reply finds no backend to match
  const closeSession = () => {
    latestBackend.current = null
    forgetChanges()
    setBackend(null)
    setMe(null)
    setToast(null)
    setChoosingBackground(false)
    setChoosingSwipes(false)
  }

  const reloadMailboxes = useCallback(async () => {
    const api = latestBackend.current
    if (!api) return
    const reload = ++reloads.current
    try {
      const fresh = await api.mail_me()
      if (api === latestBackend.current && reload > applied.current) {
        applied.current = reload
        setMe(fresh)
      }
    } catch {
      // Shown again on the next try, or the sign-in's end shows why
    }
  }, [])

  useEffect(() => {
    if (!backend) return
    const timer = window.setInterval(reloadMailboxes, MAILBOXES_REFRESH_MS)
    return () => window.clearInterval(timer)
  }, [backend, reloadMailboxes])

  // A note that closed while held, as by its own button, lets go. One that
  // takes the place of a held note stays held.
  useEffect(() => {
    if (!toast) setToastHeld(false)
  }, [toast])
  useEffect(() => {
    if (!toast || toastHeld) return
    const timer = window.setTimeout(() => setToast(null), TOAST_MS)
    return () => window.clearTimeout(timer)
  }, [toast, toastHeld])

  // Each note shown gets an id of its own
  const showToast = (note: Toast) =>
    setToast({ ...note, id: ++toastIds.current })

  // A toast's action, such as Undo
  const runToast = async (action: ToastAction) => {
    setToast(null)
    // Its end belongs to the session it began in
    const session = latestBackend.current
    // A note of its own, or its refusal, gives way to one shown since
    const shown = toastIds.current
    try {
      const note = await action.run()
      if (
        note &&
        session === latestBackend.current &&
        shown === toastIds.current
      ) {
        showToast(note)
      }
    } catch (e) {
      // With the action again, to try once more
      if (session === latestBackend.current && shown === toastIds.current) {
        showToast({ text: errorText(e), actions: [action] })
      }
    } finally {
      if (action.reload && session === latestBackend.current) {
        setRefresh((count) => count + 1)
        reloadMailboxes()
      }
    }
  }

  // The address follows the mailbox and folder shown
  useEffect(() => {
    if (local === undefined || current === 'admin') return
    const hash = hashOf(local, current)
    if (window.location.hash !== hash) {
      window.history.replaceState(null, '', hash)
    }
  }, [local, current])

  // The mailbox shown is the one this browser opens next time; a folder
  // switch leaves what another tab chose since
  useEffect(() => {
    if (local === undefined || !principal) return
    remember(principal, local)
    // From now on the choice is the mailbox shown, also when it was a
    // fallback for one the person no longer has
    setSelected(local)
  }, [local, principal])

  // An address typed or followed opens what it names, when it is one of
  // theirs; otherwise the address goes back to the mailbox shown
  const mailboxes = me?.mailboxes
  useEffect(() => {
    const follow = () => {
      const named = route()
      // Before their mailboxes load, kept until they can be checked
      if (!mailboxes || mailboxes.some((m) => m.local === named.local)) {
        if (named.local) setSelected(named.local)
      } else if (local !== undefined) {
        window.history.replaceState(null, '', hashOf(local, named.view))
      }
      setView(named.view)
    }
    window.addEventListener('hashchange', follow)
    return () => window.removeEventListener('hashchange', follow)
  }, [mailboxes, local])

  // Back to the sign-in page when the sign-in ends, rather than leaving the
  // mailbox on screen while every call fails
  useEffect(() => {
    if (!session || !principal) return
    return session.watch(() => {
      // A sign-out closed the session before it ended the sign-in
      if (!latestBackend.current) return
      setEnded(true)
      closeSession()
    })
  }, [session, principal])

  useEffect(() => {
    ;(async () => {
      try {
        const created = await createSession()
        setSession(created)
        const identity = await created.current()
        if (identity) await open(identity)
      } catch (e) {
        setError(errorText(e))
      } finally {
        setLoading(false)
      }
    })()
  }, [open])

  const choose = (chosen: string) => {
    setSelected(chosen)
    setView('inbox')
  }

  const signIn = async () => {
    if (!session) return
    signIns.current++
    try {
      setError('')
      await open(await session.signIn())
    } catch (e) {
      setError(errorText(e))
    }
  }

  const signOut = async () => {
    // Whoever signs in next starts from the system's, not this person's
    resetTheme()
    // First, as ending the sign-in at Internet Identity can be slow or fail
    closeSession()
    owner.current = null
    setDraft(null)
    setEnded(false)
    setSelected(null)
    setView('inbox')
    setError('')
    const before = signIns.current
    try {
      await session?.signOut()
    } catch (e) {
      // Not over a sign-in begun since
      if (signIns.current === before) setError(errorText(e))
    }
  }

  if (loading) return <main className="centered">Loading…</main>
  if (!backend || !me || !principal) {
    return (
      <SignIn
        onSignIn={signIn}
        error={error}
        ended={ended}
        keptDraft={draft !== null}
      />
    )
  }

  if (link === 'refused') {
    return <LinkRefused onContinue={() => setLink('none')} />
  }

  if (!shown && !me.is_admin) {
    return <NotActivated me={me} onSignOut={signOut} />
  }

  const shared = shown !== undefined && shown.members > 1n

  // A note from a folder's work, which is not this session's when it ends
  // after a new sign-in
  const notify = (note: Toast) => {
    if (latestBackend.current === backend) showToast(note)
  }

  // The folder shown again, and the mailboxes' counts
  const refreshFolder = () => {
    setRefresh((count) => count + 1)
    reloadMailboxes()
  }
  // The same for the Sent list, which keeps its own count
  const refreshSent = () => {
    setSends((count) => count + 1)
    reloadMailboxes()
  }

  const usage =
    shown &&
    `${formatBytes(shown.used_bytes)} of ${formatBytes(shown.quota_bytes)} used`

  const address = shown?.address ?? 'Administrator'
  const account = (
    <AccountMenu
      address={address}
      usage={usage}
      exportBusy={download.busy}
      onExport={box ? () => setExporting(true) : undefined}
      // Only a member keeps one
      onBackground={
        me.mailboxes.length > 0 ? () => setChoosingBackground(true) : undefined
      }
      onSwipes={
        me.mailboxes.length > 0
          ? () => {
              readSwipesAgain() // after a read that failed
              setChoosingSwipes(true)
            }
          : undefined
      }
      theme={theme}
      onTheme={
        me.mailboxes.length > 0 && hasDarkTheme()
          ? (next) =>
              showOnPage(
                chooseTheme(next).catch((e) =>
                  notify({
                    text: `The theme could not be kept: ${errorText(e)}`,
                  })
                )
              )
          : undefined
      }
      onSignOut={signOut}
    />
  )
  // The release to upgrade to, when the webmail or the backend runs an older
  // one. Not while the server has a newer webmail than this page, which then
  // needs a reload, not an upgrade
  const newer = stale
    ? null
    : newerRelease([VERSION, me.backend_version[0]], me.latest_release[0])
  // The foot of the navigation, in each of its forms
  const foot = (
    <>
      {newer && (
        <ReleaseNotice
          version={newer}
          admin={me.is_admin}
          onExpand={rail ? fold : undefined}
        />
      )}
      {account}
    </>
  )
  const brand = (
    <strong className="brand">
      {deployment().brand.logo ? <Logo /> : deployment().brand.label}
    </strong>
  )
  // The navigation, beside the page or in the ☰ drawer: the mailboxes, their
  // folders and pages; the account below it. Beside the page, its head holds
  // the ‹ that folds it to the rail.
  const navigation = (
    <>
      <div className="navigation-head">
        {brand}
        {docked && (
          <IconButton
            className="fold"
            label="Collapse side panel"
            icon="chevronLeft"
            onClick={fold}
          />
        )}
      </div>
      {!box && (
        <p className="hint" data-testid="principal">
          {principal}
        </p>
      )}
      {box && shown && (
        <>
          <MailboxMenu
            mailboxes={me.mailboxes}
            shown={shown}
            current={current !== 'admin'}
            onChoose={choose}
          />
          <ul className="navigation-folders" aria-label="Folders">
            {FOLDER_PAGES.map((page) => (
              <li key={page}>
                <button
                  aria-current={current === page}
                  onClick={() => setView(page)}
                >
                  <Icon name={PAGE_ICONS[page]} />
                  {PAGES[page]}
                </button>
              </li>
            ))}
          </ul>
          <hr />
          {MENU_PAGES.map((page) => (
            <button
              key={page}
              aria-current={current === page}
              onClick={() => setView(page)}
            >
              <Icon name={PAGE_ICONS[page]} />
              {PAGES[page]}
            </button>
          ))}
        </>
      )}
      {me.is_admin && (
        <button
          aria-current={current === 'admin'}
          onClick={() => setView('admin')}
        >
          <Icon name="admin" />
          Admin
        </button>
      )}
    </>
  )

  // Each page has a bar along the top: a folder's list has its own, the
  // other pages this one
  const listed = box !== null && (isFolder(current) || current === 'sent')

  const app = (
    <div
      className={['app', docked && 'docked', rail && 'railed', back.className]
        .filter(Boolean)
        .join(' ')}
      style={back.style}
    >
      {docked && (
        <nav className="navigation" aria-label="Navigation">
          <div className="navigation-body">{navigation}</div>
          {foot}
        </nav>
      )}
      {/* Folded: the folders as icons, and the open mailbox's unread count;
          the account at its foot */}
      {rail && (
        <nav className="navigation rail" aria-label="Folders">
          <IconButton
            className="fold"
            label="Expand side panel"
            icon="chevronRight"
            onClick={fold}
          />
          <ul>
            {box &&
              shown &&
              FOLDER_PAGES.map((page) => (
                <li key={page}>
                  <IconButton
                    label={PAGES[page]}
                    // The count the badge shows, in the button's name
                    name={
                      page === 'inbox' && shown.unseen > 0n
                        ? `${shown.unseen} unread`
                        : undefined
                    }
                    icon={PAGE_ICONS[page]}
                    aria-current={current === page}
                    onClick={() => setView(page)}
                  />
                  {page === 'inbox' && shown.unseen > 0n && (
                    <span className="badge" aria-hidden="true">
                      {shown.unseen.toString()}
                    </span>
                  )}
                </li>
              ))}
            {me.is_admin && (
              <li>
                <IconButton
                  label="Admin"
                  icon="admin"
                  aria-current={current === 'admin'}
                  onClick={() => setView('admin')}
                />
              </li>
            )}
          </ul>
          {foot}
        </nav>
      )}
      {drawer && (
        <Drawer onClose={() => setDrawer(false)} foot={foot}>
          {navigation}
        </Drawer>
      )}
      {choosingBackground && (
        <BackgroundDialog
          choice={backgroundChoice}
          onChoose={chooseBackground}
          onClose={() => setChoosingBackground(false)}
        />
      )}
      {choosingSwipes && (
        <SwipeDialog
          swipes={swipes}
          ready={swipesRead}
          onChoose={(next) =>
            chooseSwipes(next).catch((e) =>
              notify({
                text: `The swipe actions could not be kept: ${errorText(e)}`,
              })
            )
          }
          onClose={() => setChoosingSwipes(false)}
        />
      )}
      {exporting && shown && (
        <ExportDialog
          address={shown.address}
          size={shown.used_bytes}
          onDownload={download.start}
          onClose={() => setExporting(false)}
        />
      )}
      <div className="app-head" ref={setHead} />
      {!listed && (
        <AppBar>
          {/* The calendar's range again, as a folder's Refresh */}
          {current === 'calendar' && box && (
            <IconButton
              label="Refresh"
              icon="refresh"
              onClick={refreshFolder}
            />
          )}
        </AppBar>
      )}
      {/* A mailbox about to be full, and a download started from the
          navigation, shown while it runs */}
      <div className="notices">
        {shown && current !== 'admin' && (
          <FullNotice
            key={`${principal}/${local}`}
            mailbox={shown}
            principal={principal}
            admin={me.is_admin}
          />
        )}
        {download.progress && (
          <p className="download-status" role="status">
            {download.progress}
          </p>
        )}
        {download.error && (
          <p className="error" role="alert">
            {download.error}
          </p>
        )}
      </div>
      <div className="content">
        {isFolder(current) && box && shown && (
          <Inbox
            key={`${shown.local}/${current}`}
            backend={box}
            principal={principal}
            shared={shared}
            folder={current}
            notify={notify}
            onReply={(reply) =>
              setDraft((open) => open ?? { ...reply, from: shown.local })
            }
            onCounts={reloadMailboxes}
            refresh={refresh}
            onRefresh={refreshFolder}
            onBlocked={() => setView('blocked')}
            onRetention={() => setView('retention')}
            retention={retention}
            swipes={swipes}
            domain={shown.address.slice(shown.address.indexOf('@') + 1)}
          />
        )}
        {current === 'sent' && box && (
          <Sent
            key={local}
            backend={box}
            principal={principal}
            shared={shared}
            refresh={sends}
            onRefresh={refreshSent}
            notify={notify}
            onUsage={reloadMailboxes}
            onRetention={() => setView('retention')}
            retention={retention}
            swipes={swipes}
          />
        )}
        {current === 'retention' && box && (
          <RetentionSettings key={local} backend={box} onSaved={setRetention} />
        )}
        {current === 'blocked' && box && (
          <BlockedSenders
            key={local}
            backend={box}
            principal={principal}
            refresh={refresh}
          />
        )}
        {current === 'calendar' && box && backend && shown && (
          <Suspense fallback={<p className="hint">Loading the calendar…</p>}>
            <Calendar
              key={local}
              backend={box}
              address={shown.address}
              refresh={refresh}
              setOpenchat={(id) => backend.mail_openchat_set(id)}
            />
          </Suspense>
        )}
        {current === 'admin' && (
          <AdminPanel
            backend={backend}
            me={principal}
            welcome={link === 'admin'}
            onChanged={reloadMailboxes}
          />
        )}
      </div>
      {/* Compose floats at the bottom right, and gives way to a message
          being written, whose window or minimised bar is there, and to the
          calendar, whose own button adds an event. At phone width the
          settings pages have none, as common mail apps do: compose there
          would cover the page. */}
      {box &&
        shown &&
        !draft &&
        current !== 'calendar' &&
        !(phone && (current === 'admin' || MENU_PAGES.includes(current))) && (
          <IconButton
            className="fab"
            variant="primary"
            label="Compose"
            icon="compose"
            onClick={() => setDraft({ from: shown.local })}
          />
        )}
      {draft && backend && (
        <Compose
          backend={backend}
          mailboxes={me.mailboxes}
          draft={draft}
          onChange={setDraft}
          onClose={() => setDraft(null)}
          onSent={(from, clientId) => {
            // A send that ends after this draft was closed, as over a new
            // sign-in, leaves the draft open now alone
            if (sendingDraft.current?.clientId !== clientId) return
            // The folder shown stays, and a Sent list shown reloads; the note
            // leads to the Sent folder it was sent from
            setDraft(null)
            setSends((count) => count + 1)
            showToast({
              text: 'Message sent',
              actions: [
                {
                  label: 'View in Sent',
                  icon: 'send',
                  run: () => {
                    setSelected(from)
                    setView('sent')
                  },
                },
              ],
            })
          }}
        />
      )}
      <BusyBar />
      {/* The Admin page says itself what it does */}
      {current !== 'admin' && <BusyNote />}
      <ToastBar
        toast={toast}
        onAction={runToast}
        onClose={() => setToast(null)}
        onHold={setToastHeld}
      />
    </div>
  )

  return (
    <PageBar.Provider
      value={{
        title: current === 'admin' ? 'Admin' : PAGES[current],
        address,
        menu: () => setDrawer(true),
        newer: newer !== null,
        slot: head,
      }}
    >
      {app}
    </PageBar.Provider>
  )
}
