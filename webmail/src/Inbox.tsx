import {
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type FormEvent,
  type RefObject,
} from 'react'
import { Principal } from '@icp-sdk/core/principal'

import {
  errorText,
  FLAG_FLAGGED,
  FLAG_SEEN,
  FOLDER_INBOX,
  FOLDER_SPAM,
  FOLDER_TRASH,
  MESSAGE_QUARANTINED,
  MESSAGE_QUEUED,
  type Mailbox,
  type Retention,
  type SeenBy,
  type Summary,
} from './api'
import type { Draft } from './Compose'
import { attempt, BATCH, inBatches } from './batch'
import {
  formatNs,
  formatTime,
  memberName,
  messages,
  noLongerHere,
  noteOf,
  shown,
} from './format'
import { Icon, type IconName } from './Icon'
import { useInstant, useListRefusal, useRefusal } from './Instant'
import { MessageBody } from './MessageBody'
import { ExpiryMark, RetentionLine } from './Retention'
import {
  deliveredVia,
  frameBody,
  invites,
  parseMail,
  saveFile,
  type ParsedMail,
} from './mime'
import { usePhone } from './AppBar'
import {
  BackButton,
  IconButton,
  KeepButton,
  keepLabel,
  StarButton,
  starLabel,
} from './Buttons'
import {
  ListBar,
  MenuAction,
  RowPick,
  useSelectMode,
  useTicks,
  type BulkAction,
} from './Bulk'
import { Menu } from './Menu'
import { Split } from './Splitter'
import { SwipeRow, type SwipeAction } from './Swipe'
import type { SwipeChoice, Swipes } from './SwipeSettings'
import type { Toast, ToastAction } from './Toast'

const PAGE_SIZE = 50n
const REFRESH_MS = 20_000
// A search page can come back empty with a cursor, when the canister's budget
// ran out before a match: a load reads on by itself up to this many pages
const SEARCH_CALLS = 5

export type Folder = 'inbox' | 'trash' | 'spam'

const FOLDERS: Record<Folder, { number: bigint; name: string }> = {
  inbox: { number: FOLDER_INBOX, name: 'the Inbox' },
  trash: { number: FOLDER_TRASH, name: 'Trash' },
  spam: { number: FOLDER_SPAM, name: 'Spam' },
}

export const isFolder = (view: string): view is Folder =>
  Object.hasOwn(FOLDERS, view)

// What can be done to a message, by the folder it is in
type Action = {
  label: string
  icon: IconName
  danger?: true // it cannot be undone
  instant?: true // it shows at once, so its button shows no change under way
  // read: the reader's copy of the message, newer than the list's
  run: (uids: bigint[], read?: Summary | null) => Promise<unknown>
}

// One in the reader's ⋮ menu. needs: what it waits for, the sender's address
// or the reader's own mark as read, which must not land after it.
type MoreAction = {
  label: string
  icon: IconName
  needs?: 'sender' | 'mark'
  instant?: true // as an Action's
  run: (sender: string) => Promise<unknown>
}

// What a move did, as the canister replied: the uids it moved, how many it
// deleted for good instead (mail moved into Spam that arrived longer ago than
// Spam keeps mail), and how many it did neither to, being no longer in the
// folder, as when another member moved them
// `unkept`: of `moved`, the mail the move kept for ever no longer
type Moved = {
  moved: bigint[]
  deleted: number
  gone: number
  unkept: bigint[]
}

// A move of many messages, in parts the canister takes. Returns the uids it
// got through, what it did to them, and the refusal that stopped it.
async function moveAll(
  backend: Mailbox,
  uids: bigint[],
  to: Folder
): Promise<{ done: bigint[]; result: Moved; error?: unknown }> {
  const moved: bigint[] = []
  const unkept: bigint[] = []
  let deleted = 0
  const { done, error } = await inBatches(uids, async (part) => {
    const [, these, gone, ended] = await backend.mail_move(
      part,
      FOLDERS[to].number
    )
    moved.push(...these)
    unkept.push(...ended)
    deleted += gone.length
  })
  const gone = done.length - moved.length - deleted
  return { done, result: { moved, deleted, gone, unkept }, error }
}

// A message with flags set and cleared, and one kept for ever or no longer
const flaggedAs = (m: Summary, set: bigint, clear: bigint): Summary => ({
  ...m,
  flags: (m.flags | set) & ~clear,
})
const keptAs = (m: Summary, kept: boolean): Summary => ({
  ...m,
  kept,
  expires_ns: kept ? [] : m.expires_ns,
})

// The flags that star a message, or take its star off
const starring = (flags: bigint): [bigint, bigint] =>
  flags & FLAG_FLAGGED ? [0n, FLAG_FLAGGED] : [FLAG_FLAGGED, 0n]

// The note of a move, with `also` for what came with it, such as a block
function movedText(
  { moved, deleted, gone }: Moved,
  to: string,
  also: string
): string {
  const they = deleted === 1 ? 'it' : 'they'
  const text = noteOf(
    [
      [moved.length, `moved to ${to}${also && ` and ${also}`}`],
      [
        deleted,
        `deleted for good: ${they} arrived longer ago than Spam keeps mail`,
      ],
      [gone, noLongerHere(gone)],
    ],
    'Message'
  )
  return also && moved.length === 0
    ? [text, also].filter(Boolean).join('. ')
    : text
}

// Brings messages back to the folder they left, then puts back the blocks that
// went with them, only once all are back. A move refused before anything
// moved leaves all as it was, so the same Undo can be tried again; after
// that, the note says what was done and what was not. Mail moved back into
// Spam that arrived longer ago than Spam keeps mail is deleted instead, which
// the note says. Without messages it changes only the blocks, and the caller gives it
// a label that promises no mail. `keep`, the mail whose keeping for ever the
// move ended, as the canister replied, is kept again. Made here, so the toast holds
// only what it needs.
function undo(
  backend: Mailbox,
  uids: bigint[],
  from: Folder,
  {
    block = [],
    unblock = [],
    keep = [],
  }: { block?: string[]; unblock?: string[]; keep?: bigint[] } = {}
): ToastAction {
  return {
    label: 'Undo',
    icon: 'undo',
    reload: true,
    run: async () => {
      const { done, result, error } = await moveAll(backend, uids, from)
      if (error && done.length === 0) throw error
      // Kept again, what came back of it, also when the rest was refused
      const rekeep = keep.filter((uid) => result.moved.includes(uid))
      let rekept = 0
      await inBatches(rekeep, async (part) => {
        rekept += (await backend.mail_keep(part, true)).length
      })
      const unkept = rekeep.length - rekept
      const unkeptText =
        unkept > 0 ? `Couldn't keep ${unkept} for ever again` : ''
      if (error) {
        const blocks = block.length + unblock.length > 0
        return {
          text: [
            movedText(result, FOLDERS[from].name, ''),
            `Couldn't move ${uids.length - done.length} back: ${errorText(error)}`,
            ...(blocks ? ["Senders' blocks unchanged"] : []),
            ...(unkeptText ? [unkeptText] : []),
          ].join('. '),
        }
      }
      // Each apart, so a refused one leaves the others to go through
      const replies = await Promise.allSettled([
        ...unblock.map((address) => backend.mail_unblock(address)),
        ...block.map((address) => backend.mail_block(address)),
      ])
      const refused = (list: string[], offset: number) =>
        list.filter((_, i) => replies[offset + i].status === 'rejected')
      const unblocked = refused(unblock, 0)
      const blocked = refused(block, unblock.length)
      const them = (list: string[]) => (list.length === 1 ? 'it' : 'them')
      // Each message back, to block from; not when one was deleted for good
      const back = uids.length > 0 && result.moved.length === uids.length
      const parts = [
        result.deleted + result.gone > 0 ||
        unblocked.length + blocked.length > 0 ||
        unkept > 0
          ? movedText(result, FOLDERS[from].name, '')
          : '',
        unblocked.length > 0
          ? `Couldn't unblock ${unblocked.join(', ')}: unblock ${them(unblocked)} under Blocked senders`
          : '',
        blocked.length > 0
          ? `Couldn't block ${blocked.join(', ')} again` +
            (back ? `: block ${them(blocked)} from the message` : '')
          : '',
        unkeptText,
      ].filter((part) => part !== '')
      if (parts.length > 0) return { text: parts.join('. ') }
    },
  }
}

function when(summary: Summary): string {
  return summary.sent_at > 0n
    ? formatTime(Number(summary.sent_at) * 1000)
    : formatNs(summary.received_ns)
}

// An address as the canister keeps it: only A to Z in lower case
const kept = (address: string) =>
  address.replace(/[A-Z]/g, (c) => c.toLowerCase())

function senderOf(summary: Summary): string {
  return shown(summary.sender || summary.envelope_from)
}

// A summary as the list shows it: see `shown`. The sender is shown through
// senderOf, which may take it from the envelope.
const shownSummary = (summary: Summary): Summary => ({
  ...summary,
  subject: shown(summary.subject),
  preview: shown(summary.preview),
})

function quote(mail: ParsedMail): string {
  return (
    `\n\nOn ${mail.date}, ${mail.from} wrote:\n` +
    mail.text
      .split('\n')
      .map((l) => `> ${l}`)
      .join('\n')
  )
}

function Reader({
  backend,
  principal,
  shared,
  summary,
  storedFlags,
  touched,
  actions,
  onSpam,
  onStar,
  onKeep,
  onInvitation,
  more,
  onReply,
  onFlags,
  onSeen,
  onRefused,
  onBack,
}: {
  backend: Mailbox
  principal: string // the reader's own
  shared: boolean // the mailbox has other members, or had
  summary: Summary
  storedFlags: bigint // its flags without the changes under way
  // The flags changed on this page since each message started loading, here
  // or in the list: its reply must not undo them
  touched: RefObject<Map<bigint, bigint>>
  actions: Action[] // the folder's, for this message
  // In the Inbox: to Spam, blocking the sender the message as read names
  onSpam?: (read: Summary | null) => Promise<unknown>
  onStar: () => Promise<unknown> // stars the message, or takes its star off
  // In the Inbox: keeps the message for ever, or no longer
  onKeep?: () => Promise<unknown>
  // Outside Spam: adds the message's invitation to the calendar, and tells
  // whether it was not there
  onInvitation?: () => Promise<boolean>
  more: MoreAction[] // the folder's, in the ⋮ menu
  onReply: (draft: Omit<Draft, 'from'>) => void // from the mailbox shown
  // The flags set and cleared, applied to the latest state: another change
  // may have landed while this one was under way
  onFlags: (set: bigint, clear: bigint) => void
  onSeen: () => Promise<void> // marks the message read, as it opens
  onRefused: (text: string) => void // for a refusal once the reader is gone
  onBack: () => void // to the list, at phone width
}) {
  const [raw, setRaw] = useState<Uint8Array | null>(null)
  const [mail, setMail] = useState<ParsedMail | null>(null)
  const [unparsed, setUnparsed] = useState(false)
  const [error, setError] = useState('')
  // A refused flag or delete, apart from the message's own error, which it
  // must not hide
  const [actionError, setActionError] = useState('')
  // The backend could not process a quarantined message, and it may have been
  // made to harm whatever reads it: it shows as plain text until asked. The
  // state comes with the message, as it may have changed since the list loaded.
  const [state, setState] = useState(summary.state)
  // Who opened the message, and when each first did
  const [seenBy, setSeenBy] = useState<SeenBy[]>([])
  // Its mark as read is made, or was not needed
  const [settled, setSettled] = useState(false)
  // The message as read here, newer than the list's: its From address as the
  // canister read it, else the envelope's, is the sender, none while it
  // loads, so a quick click cannot block the wrong one
  const [read, setRead] = useState<Summary | null>(null)
  const sender = read ? read.sender_address || read.envelope_from : ''
  const quarantined = state === MESSAGE_QUARANTINED
  const [formatted, setFormatted] = useState(false)
  const plain = quarantined && !formatted
  const rawText = useMemo(
    () => (raw && (plain || unparsed) ? new TextDecoder().decode(raw) : ''),
    [raw, plain, unparsed]
  )
  // Built once per message: it parses the message and encodes its images
  const framed = useMemo(
    () => (mail?.html ? frameBody(mail.html, mail.attachments) : null),
    [mail]
  )
  // Its remote images, blocked until asked for, as loading them tells the
  // sender when it was read; asked for this time only, so opening the message
  // again blocks them again
  const [images, setImages] = useState(false)
  const invited = useMemo(() => mail !== null && invites(mail), [mail])
  const [invitedText, setInvitedText] = useState('')
  const [adding, setAdding] = useState(false)

  // Mounted once per message (keyed by uid), so its state starts empty
  useEffect(() => {
    let current = true
    const listed = storedFlags
    // Being marked unread as it opens: the canister may still say it is read
    const unmarking = (storedFlags & ~summary.flags & FLAG_SEEN) !== 0n
    touched.current.set(summary.uid, 0n)
    ;(async () => {
      try {
        const full = await backend.mail_get(summary.uid)
        if (current) {
          setState(full.summary.state)
          setRead(full.summary)
          setRaw(Uint8Array.from(full.raw))
          setSeenBy(full.seen_by)
          // Only what changed since the list loaded, as when another member
          // flagged or read it, so a change made here meanwhile stays
          const flags = full.summary.flags
          const mine = touched.current.get(summary.uid) ?? 0n
          onFlags(flags & ~listed & ~mine, listed & ~flags & ~mine)
        }
        // Every member who opens a message is recorded once, also after
        // another member read it
        const recorded = full.seen_by.some(
          (seen) => seen.principal.toText() === principal
        )
        const unread = unmarking || (full.summary.flags & FLAG_SEEN) === 0n
        // Marked read or unread by hand while it loaded: that choice stays
        const byHand =
          ((touched.current.get(summary.uid) ?? 0n) & FLAG_SEEN) !== 0n
        if ((unread || !recorded) && !byHand) {
          try {
            await onSeen()
            if (current && !recorded) {
              const self = {
                principal: Principal.fromText(principal),
                name: [] as [],
                at_ns: BigInt(Date.now()) * 1_000_000n,
              }
              setSeenBy((seen) => [...seen, self])
            }
          } catch (e) {
            // During a download of the mailbox or an upgrade of the server it
            // stays unread, without an error
            if (!/^(downloading|busy):/.test(errorText(e))) throw e
          }
        }
      } catch (e) {
        if (current) setError(errorText(e))
      } finally {
        if (current) setSettled(true)
      }
    })()
    return () => {
      current = false
    }
    // Flags change as a result of opening: only a new message reloads this
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [backend, summary.uid])

  useEffect(() => {
    if (!raw || plain) return
    let current = true
    ;(async () => {
      try {
        const parsed = await parseMail(raw)
        if (current) setMail(parsed)
      } catch {
        // Mail the parser cannot read stays readable as text
        if (current) setUnparsed(true)
      }
    })()
    return () => {
      current = false
    }
  }, [raw, plain])

  // A refusal stays beside the message
  const act = (run: () => Promise<unknown>) => attempt(run, setActionError)
  const refused = useRefusal(setActionError, onRefused)
  // For a change that shows at once
  const instantly = (run: () => Promise<unknown>) => {
    attempt(run, refused)
  }

  const reply = () => {
    if (!mail) return
    const subject = /^re:/i.test(mail.subject)
      ? mail.subject
      : `Re: ${mail.subject}`
    // An address with a mark in it is left out: as it came it shows as
    // something else, and cleaned it is another address
    const to =
      shown(mail.fromAddress) === mail.fromAddress ? mail.fromAddress : ''
    onReply({ to, subject, body: quote(mail) })
  }

  const via = mail
    ? deliveredVia(mail.fromAddress, summary.envelope_from)
    : null
  const files = mail?.attachments.filter((a) => !a.inline || !a.contentId) ?? []
  const subject = summary.subject || '(no subject)'
  const phone = usePhone()
  const flagged = (summary.flags & FLAG_FLAGGED) !== 0n
  const star: BulkAction = {
    label: starLabel(flagged),
    icon: 'star',
    run: () => instantly(onStar),
  }
  const kept = summary.kept
  const keep: BulkAction | undefined = onKeep && {
    label: keepLabel(kept),
    icon: 'keep',
    run: () => instantly(onKeep),
  }
  const spam: BulkAction | undefined = onSpam && {
    label: 'Spam',
    icon: 'spam',
    run: () => act(() => onSpam(read)),
  }
  // The ⋮'s items: the folder's own, after the star and Spam at phone width,
  // where the toolbar has no room for them
  const menuItems = [
    ...(phone ? [star, keep, spam] : [])
      .filter((action) => action !== undefined)
      .map((action) => ({ action, disabled: false })),
    ...more.map((action) => ({
      action: {
        ...action,
        run: () => (action.instant ? instantly : act)(() => action.run(sender)),
      },
      disabled:
        (action.needs === 'sender' && !sender) ||
        (action.needs === 'mark' && !settled),
    })),
  ]

  return (
    <article className="reader">
      {/* At phone width, the bar along the top */}
      <div className={phone ? 'toolbar appbar' : 'toolbar'}>
        <BackButton onClick={onBack} />
        {phone && <strong className="toolbar-title">{subject}</strong>}
        <IconButton
          label="Reply"
          icon="reply"
          onClick={reply}
          disabled={!mail}
        />
        {actions.map((action) => (
          <IconButton
            key={action.label}
            variant={action.danger ? 'danger' : undefined}
            label={action.label}
            icon={action.icon}
            onClick={() => act(() => action.run([summary.uid], read))}
          />
        ))}
        {!phone && <StarButton flagged={flagged} onClick={star.run} />}
        {!phone && keep && <KeepButton kept={kept} onClick={keep.run} />}
        {!phone && spam && (
          <IconButton label={spam.label} icon={spam.icon} onClick={spam.run} />
        )}
        {menuItems.length > 0 && (
          <Menu label="More actions">
            {menuItems.map(({ action, disabled }) => (
              <MenuAction
                key={action.label}
                action={action}
                disabled={disabled}
              />
            ))}
          </Menu>
        )}
        {(shared ||
          seenBy.some((seen) => seen.principal.toText() !== principal)) && (
          <details className="seen-by">
            <summary>Seen by {seenBy.length}</summary>
            <ul aria-label="Seen by">
              {seenBy.map((seen) => {
                const who = seen.principal.toText()
                return (
                  <li key={who}>
                    <span>{memberName(who, seen.name, principal)}</span>
                    <span className="date">{formatNs(seen.at_ns)}</span>
                  </li>
                )
              })}
            </ul>
          </details>
        )}
      </div>
      {error && (
        <p className="error" role="alert">
          {error}
        </p>
      )}
      {actionError && (
        <p className="error" role="alert">
          {actionError}
        </p>
      )}
      {quarantined && (
        <div className="warning" role="status" data-testid="quarantine-warning">
          <p>
            This message could not be processed. It may be malformed, or crafted
            to cause harm: be careful with its links and attachments.
          </p>
          {!formatted && raw && (
            <IconButton
              label="Show it formatted anyway"
              icon="show"
              onClick={() => setFormatted(true)}
            />
          )}
        </div>
      )}
      {!mail && !rawText && !error && <p className="hint">Loading…</p>}
      {mail && (
        <>
          <h2 data-testid="subject">{mail.subject || '(no subject)'}</h2>
          <dl className="headers">
            <dt>From</dt>
            <dd>
              {mail.from}
              {via && (
                <span className="via" data-testid="via">
                  {' '}
                  via {shown(via)}
                </span>
              )}
            </dd>
            <dt>To</dt>
            <dd>{mail.to}</dd>
            {mail.cc && (
              <>
                <dt>Cc</dt>
                <dd>{mail.cc}</dd>
              </>
            )}
            <dt>Date</dt>
            <dd>{when(summary)}</dd>
          </dl>
          {files.length > 0 && (
            <ul className="attachments" aria-label="Attachments">
              {files.map((file, index) => (
                <li key={index}>
                  <button onClick={() => saveFile(file.filename, file.content)}>
                    {file.filename} ({Math.ceil(file.content.length / 1024)} KB)
                  </button>
                </li>
              ))}
            </ul>
          )}
          {invited && onInvitation && !quarantined && (
            <div className="invited">
              <IconButton
                label="Add to calendar"
                icon="calendar"
                disabled={adding}
                onClick={async () => {
                  setAdding(true)
                  await act(async () =>
                    setInvitedText(
                      (await onInvitation())
                        ? 'Added to the calendar, not accepted yet.'
                        : 'The calendar has this invitation, or a later one.'
                    )
                  )
                  setAdding(false)
                }}
              />
              <p role="status">
                {invitedText || 'This message invites you to an event.'}
              </p>
            </div>
          )}
          {framed?.remote && !images && (
            <div className="images-hidden">
              <IconButton
                label="Show images"
                icon="image"
                onClick={() => setImages(true)}
              />
              <p>
                Images from the web are hidden. Showing them tells the sender
                that you opened this message.
              </p>
            </div>
          )}
          {framed ? (
            <MessageBody framed={framed} images={images} />
          ) : (
            <pre className="body text">{mail.text}</pre>
          )}
        </>
      )}
      {rawText && <pre className="body text">{rawText}</pre>}
    </article>
  )
}

export function Inbox({
  backend,
  principal,
  shared,
  folder,
  notify,
  onReply,
  onCounts,
  refresh,
  onRefresh,
  onBlocked,
  onRetention,
  retention,
  swipes,
  domain,
}: {
  backend: Mailbox
  principal: string
  shared: boolean
  folder: Folder
  notify: (toast: Toast) => void
  onCounts: () => void
  onReply: (draft: Omit<Draft, 'from'>) => void
  refresh: number
  onRefresh: () => void // the folder and the mailboxes' counts again
  onBlocked: () => void // to the Blocked senders page
  onRetention: () => void // to the Retention page
  retention: Retention | null // how long each box keeps mail
  swipes: Swipes // what a swipe to each side does, on a touch screen
  domain: string // the mailbox's own, whose addresses Spam never blocks
}) {
  const here = FOLDERS[folder].number
  // As the canister gave them; `items` has the changes under way too
  const [stored, setItems] = useState<Summary[]>([])
  const { show, change, settled } = useInstant<Summary>((m) => m.uid)
  const items = stored.map(show)
  // Where the list goes on, and the search it belongs to
  const [more, setMore] = useState<{ search: string; cursor: [] | [bigint] }>({
    search: '',
    cursor: [],
  })
  // The message open, also without the changes under way
  const [open, setSelected] = useState<Summary | null>(null)
  const selected = open && show(open)
  // The messages ticked for an action on all of them
  const ticks = useTicks(items.map((m) => m.uid))
  const select = useSelectMode(ticks)
  const phone = usePhone()
  const [query, setQuery] = useState('')
  const [activeQuery, setActiveQuery] = useState('')
  // The bar's search field. At phone width it takes the whole bar: opened
  // by its 🔍, and while a search is shown, as one made at a wider width.
  const [searchOpened, setSearchOpened] = useState(false)
  const searching = (phone && searchOpened) || activeQuery !== ''
  // The focus goes into the field as 🔍 opens it, and to 🔍 as the field
  // closes under it, or wider, back to the field as its ✕ goes; a field
  // there for a search made before takes none
  const searchField = useRef<HTMLInputElement>(null)
  const searchButton = useRef<HTMLButtonElement>(null)
  const wasSearching = useRef(searching)
  useEffect(() => {
    if (wasSearching.current === searching) return
    wasSearching.current = searching
    if (searching) searchField.current?.focus()
    else if (document.activeElement === document.body) {
      ;(searchButton.current ?? searchField.current)?.focus()
    }
  }, [searching])
  // The search shown now, for a reload by work that began under another
  const searched = useRef('')
  const [error, setError] = useState('')
  // Replies can arrive out of order, and only the newest may be shown
  const latestLoad = useRef(0)
  // Flags set and mail moved here, which a reply read before them would undo
  const changes = useRef(0)
  const olderShown = useRef(false)
  const touched = useRef(new Map<bigint, bigint>())

  const load = useCallback(
    async (from: [] | [bigint], append: boolean, search: string) => {
      const request = ++latestLoad.current
      const readPage = (cursor: [] | [bigint]) =>
        search
          ? backend.mail_search({
              query: search,
              folder: here,
              cursor,
              limit: PAGE_SIZE,
            })
          : backend.mail_list({ folder: here, cursor, limit: PAGE_SIZE })
      try {
        let read = changes.current
        let at = from
        let page = await readPage(at)
        for (let calls = 1; request === latestLoad.current; ) {
          if (read !== changes.current) {
            // Read before a change made here: read again, so the change stays
            read = changes.current
          } else if (
            page.items.length === 0 &&
            page.cursor.length > 0 &&
            calls < SEARCH_CALLS
          ) {
            // Nothing found before the canister's budget ran out: on from there
            at = page.cursor
            calls++
          } else {
            break
          }
          page = await readPage(at)
        }
        if (request !== latestLoad.current) return
        olderShown.current = append
        const summaries = page.items.map(shownSummary)
        setItems((previous) =>
          append ? [...previous, ...summaries] : summaries
        )
        setMore({ search, cursor: page.cursor })
        setError('')
      } catch (e) {
        if (request === latestLoad.current) setError(errorText(e))
      }
    },
    [backend, here]
  )

  useEffect(() => {
    load([], false, activeQuery)
    if (activeQuery) return
    // Refreshing replaces the list with its first page, so not while reading older mail
    const timer = window.setInterval(() => {
      if (!olderShown.current) load([], false, '')
    }, REFRESH_MS)
    return () => window.clearInterval(timer)
  }, [load, activeQuery, refresh])

  // The first page again, of the search shown now
  const reload = () => load([], false, searched.current)

  // A list load under way began before this change: its reply must not undo it
  const updateFlags = (uids: bigint[], set: bigint, clear: bigint) => {
    if (uids.length === 0 || (set | clear) === 0n) return
    changes.current++
    const changed = new Set(uids)
    const apply = (m: Summary) =>
      changed.has(m.uid) ? flaggedAs(m, set, clear) : m
    setItems((previous) => previous.map(apply))
    setSelected((previous) => previous && apply(previous))
  }

  // Kept for ever, or no longer: the list and the reader show it at once, but
  // for mail not parsed yet, which the canister skips
  const keep = (uids: bigint[], kept: boolean) => {
    // As of the click: it may be parsed by the time the reply lands
    const now = listed()
    const queued = new Set(
      uids.filter((uid) => now.get(uid)?.state === MESSAGE_QUEUED)
    )
    return change(
      uids,
      'kept',
      (m) => (queued.has(m.uid) ? m : keptAs(m, kept)),
      async () => {
        const changed = new Set<bigint>()
        const { done, error } = await inBatches(uids, async (part) => {
          for (const uid of await backend.mail_keep(part, kept))
            changed.add(uid)
        })
        changes.current++
        // It skips mail kept so already too, as by another member
        const asked = new Set(done)
        const apply = (m: Summary) =>
          changed.has(m.uid) || (asked.has(m.uid) && !queued.has(m.uid))
            ? keptAs(m, kept)
            : m
        setItems((previous) => previous.map(apply))
        setSelected((previous) => previous && apply(previous))
        if (error) throw error
      }
    )
  }

  // Takes messages that moved or were deleted off the list and the reader
  const drop = (uids: bigint[]) => {
    if (uids.length === 0) return
    changes.current++
    const gone = new Set(uids)
    setItems((previous) => previous.filter((m) => !gone.has(m.uid)))
    ticks.untick(gone)
    setSelected((previous) =>
      previous && gone.has(previous.uid) ? null : previous
    )
  }

  const anyUnread = (uids: bigint[]) => {
    const asked = new Set(uids)
    return items.some((m) => asked.has(m.uid) && (m.flags & FLAG_SEEN) === 0n)
  }

  // The list's copy of each message, newer than the reader's, read before a
  // move takes them off it
  const listed = () =>
    new Map([...(selected ? [selected] : []), ...items].map((m) => [m.uid, m]))

  // Out of this folder, for the caller to say so. What moved before a
  // refusal leaves the list, and when some of it was no longer here, the
  // list loads again.
  const moveOut = async (uids: bigint[], to: Folder) => {
    // Not past a keep under way: the move ends it, and Undo makes it again
    await settled(uids, 'kept')
    const outcome = await moveAll(backend, uids, to)
    // Mail deleted instead of going to Spam gives the mailbox more room
    if (anyUnread(outcome.done) || outcome.result.deleted > 0) onCounts()
    drop(outcome.done)
    if (outcome.result.gone > 0) reload()
    return outcome
  }

  const move = async (uids: bigint[], to: Folder) => {
    const { done, result, error } = await moveOut(uids, to)
    if (done.length > 0) {
      notify({
        text: movedText(result, FOLDERS[to].name, ''),
        // Only what the canister moved: mail deleted for good cannot come
        // back, and mail another member moved before this click is not
        // pulled back
        actions:
          result.moved.length > 0
            ? [
                undo(backend, result.moved, folder, {
                  keep: result.unkept,
                }),
              ]
            : undefined,
      })
    }
    if (error) throw error
  }

  // To Spam blocks the From address of each message, and from Spam to the
  // Inbox unblocks it. Undo takes back only what the canister replied this
  // click changed: a refused or lost call may have met a block made before,
  // which stays. With no mail moved, the note offers that alone. Spam blocks
  // no address of the mailbox's own domain or its subdomains, which spam
  // often claims to be from. Mail with no From address only moves. The reader
  // closes with the move, so the note says what failed after it.
  const judge = async (
    uids: bigint[],
    to: 'spam' | 'inbox',
    read: Summary | null = null // the reader's copy, parsed maybe since
  ) => {
    const spam = to === 'spam'
    const before = listed()
    if (read?.sender_address) before.set(read.uid, read)
    const { done, result, error } = await moveOut(uids, to)
    const ours = (address: string) =>
      address.endsWith(`@${kept(domain)}`) ||
      address.endsWith(`.${kept(domain)}`)
    const tried = [
      ...new Set(
        done.map((uid) => kept(before.get(uid)?.sender_address ?? ''))
      ),
    ].filter((address) => address !== '' && !(spam && ours(address)))
    const results = await Promise.allSettled(
      tried.map((address) =>
        spam ? backend.mail_block(address) : backend.mail_unblock(address)
      )
    )
    if (done.length > 0) {
      const changed = tried.filter((_, i) => {
        const reply = results[i]
        return reply.status === 'fulfilled' && reply.value
      })
      const refused = tried.filter((_, i) => results[i].status === 'rejected')
      const who = (list: string[]) =>
        list.length === 1 ? list[0] : `${list.length} senders`
      let text = movedText(
        result,
        FOLDERS[to].name,
        changed.length > 0
          ? `${who(changed)} ${spam ? 'blocked' : 'unblocked'}`
          : ''
      )
      const refusal = results.find((r) => r.status === 'rejected')?.reason
      if (refused.length > 0) {
        text +=
          `. ${spam ? 'Blocking' : 'Unblocking'} ${who(refused)}` +
          ` failed: ${errorText(refusal)}`
      }
      const changes = spam ? { unblock: changed } : { block: changed }
      let actions: ToastAction[] | undefined
      if (result.moved.length > 0) {
        actions = [
          undo(backend, result.moved, folder, {
            ...changes,
            keep: result.unkept,
          }),
        ]
      } else if (changed.length > 0) {
        const named: Pick<ToastAction, 'label' | 'icon'> = spam
          ? { label: 'Unblock', icon: 'unblock' }
          : { label: 'Block again', icon: 'block' }
        actions = [{ ...undo(backend, [], folder, changes), ...named }]
      }
      notify({ text, actions })
    }
    if (error) throw error
  }

  // For good, once confirmed
  const deleteForever = async (uids: bigint[]) => {
    if (
      !window.confirm(
        `Delete ${messages(uids.length, 'this message')} forever?`
      )
    )
      return
    const { done, error } = await inBatches(uids, (part) =>
      backend.mail_delete(part, here)
    )
    // The mailbox has more room, too
    if (done.length > 0) onCounts()
    drop(done)
    if (error) throw error
  }

  const flag = async (uids: bigint[], set: bigint, clear: bigint) => {
    // Before the call, so a message loading in the reader keeps the change
    touch(uids, set | clear)
    await storeFlags(uids, set, clear)
  }
  const touch = (uids: bigint[], flags: bigint) => {
    for (const uid of uids) {
      if (touched.current.has(uid))
        touched.current.set(uid, touched.current.get(uid)! | flags)
    }
  }
  // The list and the reader show it at once
  const storeFlags = (uids: bigint[], set: bigint, clear: bigint) => {
    const seen = ((set | clear) & FLAG_SEEN) !== 0n
    return change(
      uids,
      seen ? 'seen' : 'star',
      (m) => flaggedAs(m, set, clear),
      async () => {
        const { done, error } = await inBatches(uids, (part) =>
          backend.mail_set_flags(part, set, clear)
        )
        updateFlags(done, set, clear)
        // Also for a message opened since the click. Its read mark is left
        // out: opening it makes that.
        touch(done, (set | clear) & FLAG_FLAGGED)
        if (seen) onCounts()
        if (error) throw error
      }
    )
  }

  // Every message in Trash or Spam, page by page. The walk follows the
  // cursor, so a page that still lists mail deleted already, as a replica
  // that lags can, neither repeats nor ends it.
  const empty = async () => {
    if (
      !window.confirm(
        `Delete every message in ${FOLDERS[folder].name} forever?`
      )
    )
      return
    try {
      let cursor: [] | [bigint] = []
      do {
        const page = await backend.mail_list({
          folder: here,
          cursor,
          limit: BigInt(BATCH),
        })
        if (page.items.length > 0) {
          await backend.mail_delete(
            page.items.map((m) => m.uid),
            here
          )
        }
        cursor = page.cursor
      } while (cursor.length > 0)
    } finally {
      // Also after a refusal: what went before is gone from the list
      setSelected(null)
      onCounts()
      await reload()
    }
  }

  // New mail from the address goes to Spam. Undo lifts only a block this
  // made, as the canister replies.
  const block = async (address: string) => {
    const made = await backend.mail_block(address)
    notify({
      text: made ? `Blocked ${address}` : `${address} was blocked already`,
      actions: made
        ? [undo(backend, [], folder, { unblock: [address] })]
        : undefined,
    })
  }

  // The reader's ⋮ menu, by folder
  const readerMore = (uid: bigint): MoreAction[] => {
    if (folder === 'inbox') {
      return [
        {
          label: 'Mark unread',
          icon: 'mail',
          needs: 'mark',
          instant: true,
          // Back to the list
          run: () => {
            const marked = markUnread.run([uid])
            setSelected(null)
            return marked
          },
        },
      ]
    }
    if (folder === 'spam') {
      return [
        { label: 'Block sender', icon: 'block', needs: 'sender', run: block },
      ]
    }
    return []
  }

  // A refusal in the list shows above it
  const act = (run: () => Promise<unknown>) => attempt(run, setError)
  const refused = useListRefusal(phone && selected !== null, setError, notify)
  // Runs an action; one that shows at once returns nothing to wait for
  const start = (action: Action, uids: bigint[]) => {
    const run = () => action.run(uids)
    if (!action.instant) return act(run)
    attempt(run, refused)
  }

  const searchFor = (text: string) => {
    searched.current = text
    setActiveQuery(text)
  }
  const submitSearch = (e: FormEvent) => {
    e.preventDefault()
    setSelected(null)
    const text = query.trim()
    // An empty one closes the bar's field, as its ✕ does
    if (text === '') setSearchOpened(false)
    searchFor(text)
  }
  const clearSearch = () => {
    setQuery('')
    searchFor('')
  }

  const toTrash: Action = {
    label: 'Delete',
    icon: 'trash',
    run: (uids) => move(uids, 'trash'),
  }
  const toSpam: Action = {
    label: 'Spam',
    icon: 'spam',
    run: (uids) => judge(uids, 'spam'),
  }
  const restore: Action = {
    label: folder === 'spam' ? 'Not spam' : 'Restore',
    icon: folder === 'spam' ? 'inbox' : 'undo',
    run: (uids, read) =>
      folder === 'spam' ? judge(uids, 'inbox', read) : move(uids, 'inbox'),
  }
  const forever: Action = {
    label: 'Delete forever',
    icon: 'trash',
    danger: true,
    run: deleteForever,
  }
  const markRead: Action = {
    label: 'Mark read',
    icon: 'mailOpen',
    instant: true,
    run: (uids) => flag(uids, FLAG_SEEN, 0n),
  }
  const markUnread: Action = {
    label: 'Mark unread',
    icon: 'mail',
    instant: true,
    run: (uids) => flag(uids, 0n, FLAG_SEEN),
  }
  const star: Action = {
    label: 'Star',
    icon: 'star',
    instant: true,
    run: (uids) => flag(uids, FLAG_FLAGGED, 0n),
  }
  const starOne = (m: Summary): Action => ({
    ...star,
    run: (uids) => flag(uids, ...starring(m.flags)),
  })
  const keepOne = (m: Summary): Action => ({
    label: keepLabel(m.kept),
    icon: 'keep',
    instant: true,
    run: (uids) => keep(uids, !m.kept),
  })
  const keepAll: Action = {
    label: 'Keep for ever',
    icon: 'keep',
    instant: true,
    run: (uids) => keep(uids, true),
  }
  // A message's own; the reader has Spam and Mark unread apart
  const actions = folder === 'inbox' ? [toTrash] : [restore, forever]
  const bulkActions =
    folder === 'inbox'
      ? [toTrash, toSpam, markRead, markUnread, keepAll]
      : actions
  // Each for the messages ticked
  const bulk = (list: Action[]): BulkAction[] =>
    list.map((action) => ({
      ...action,
      run: () => start(action, ticks.ticked),
    }))
  const emptyFolder: BulkAction | undefined =
    folder !== 'inbox' && !activeQuery
      ? {
          label: `Empty ${FOLDERS[folder].name}`,
          icon: 'trash',
          danger: true,
          run: () => act(empty),
        }
      : undefined
  // A swipe's action on a row, by the member's choice, where this folder has
  // it: none in Trash, or while messages are being selected
  const swipeAction = (
    choice: SwipeChoice,
    m: Summary
  ): SwipeAction | undefined => {
    if (folder === 'trash' || select.selecting) return undefined
    const unread = (m.flags & FLAG_SEEN) === 0n
    const swiped = (
      action: Action,
      tone: SwipeAction['tone'],
      leaves: boolean
    ): SwipeAction => ({
      label: action.label,
      icon: action.icon,
      tone,
      leaves,
      // Left the list unless refused: mail moved meanwhile goes at the reload
      run: async () => {
        if (action.instant) {
          start(action, [m.uid])
          return false
        }
        let done = false
        await act(async () => {
          await action.run([m.uid])
          done = true
        })
        return done
      },
    })
    switch (choice) {
      case 'trash':
        return swiped(toTrash, 'danger', true)
      case 'spam':
        return folder === 'spam'
          ? swiped(restore, 'accent', true)
          : swiped(toSpam, 'warning', true)
      case 'keep':
        // As in the reader: in the Inbox, once the message is parsed
        return folder === 'inbox' && m.state !== MESSAGE_QUEUED
          ? swiped(keepOne(m), 'accent', false)
          : undefined
      case 'read':
        return swiped(unread ? markRead : markUnread, 'accent', false)
      default:
        return undefined
    }
  }
  const placeholder =
    folder === 'inbox' ? 'Search mail' : `Search ${FOLDERS[folder].name}`
  // Only the search shown now goes on, from where its own pages ended
  const cursor: [] | [bigint] = more.search === activeQuery ? more.cursor : []
  // A search with a cursor left, or whose first page is on its way, has not
  // looked everywhere yet
  let emptyHint = `Nothing in ${FOLDERS[folder].name}.`
  if (folder === 'inbox') emptyHint = 'No mail yet.'
  if (activeQuery) {
    emptyHint =
      cursor.length > 0 || more.search !== activeQuery
        ? 'No matches yet.'
        : 'No matches.'
  }

  return (
    <Split reading={selected !== null}>
      <section
        className={select.on ? 'list selecting' : 'list'}
        aria-label="Messages"
      >
        {/* The page's bar, or the selection bar; at phone width the search
            field takes the whole bar while it is open */}
        <ListBar
          select={select}
          ticks={ticks}
          actions={bulk([...bulkActions, star])}
          listed={items.length > 0}
          empty={emptyFolder}
          bare={phone && searching}
          reading={selected !== null}
          onRefresh={onRefresh}
          items={
            folder === 'spam' && (
              <MenuAction
                action={{
                  label: 'Blocked senders',
                  icon: 'block',
                  run: onBlocked,
                }}
              />
            )
          }
        >
          {phone && !searching ? (
            <IconButton
              ref={searchButton}
              label="Search"
              icon="search"
              onClick={() => setSearchOpened(true)}
            />
          ) : (
            <>
              <form
                className="appbar-search"
                role="search"
                onSubmit={submitSearch}
              >
                <input
                  ref={searchField}
                  aria-label="Search mail"
                  placeholder={placeholder}
                  value={query}
                  onChange={(e) => setQuery(e.target.value)}
                />
              </form>
              {/* Wider, the field stays: its ✕ only ends a search */}
              {searching && (
                <IconButton
                  label={phone ? 'Close search' : 'Clear search'}
                  icon="close"
                  onClick={() => {
                    clearSearch()
                    setSearchOpened(false)
                  }}
                />
              )}
            </>
          )}
        </ListBar>
        <RetentionLine
          retention={retention}
          box={folder}
          onChange={onRetention}
        />
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
        {items.length === 0 && !error && <p className="hint">{emptyHint}</p>}
        <ul>
          {items.map((m, at) => {
            const title =
              m.state === MESSAGE_QUEUED
                ? 'Arriving…'
                : m.subject || '(no subject)'
            const flagged = (m.flags & FLAG_FLAGGED) !== 0n
            const unread = (m.flags & FLAG_SEEN) === 0n
            // On hover: a message's own action in the row
            const rowButton = (action: Action) => (
              <IconButton
                key={action.icon}
                variant="bare"
                label={action.label}
                name={title}
                icon={action.icon}
                onClick={() => start(action, [m.uid])}
              />
            )
            return (
              <SwipeRow
                key={m.uid.toString()}
                className="message-row"
                left={swipeAction(swipes.left, m)}
                right={swipeAction(swipes.right, m)}
              >
                <RowPick ticks={ticks} id={m.uid} name={title} />
                <StarButton
                  flagged={flagged}
                  name={title}
                  onClick={() => start(starOne(m), [m.uid])}
                />
                <button
                  className={unread ? 'message unread' : 'message'}
                  aria-current={selected?.uid === m.uid}
                  {...select.row(m.uid, () => setSelected(stored[at]))}
                >
                  <span className="who">{senderOf(m)}</span>
                  <span className="date">
                    <ExpiryMark
                      kept={m.kept}
                      expires={m.expires_ns}
                      box={folder}
                    />
                    {when(m)}
                  </span>
                  <span className="subject">
                    {title}
                    {m.attachments > 0n ? (
                      <Icon name="paperclip" label="Has attachments" />
                    ) : null}
                    {m.state === MESSAGE_QUARANTINED
                      ? ' (could not be processed)'
                      : ''}
                  </span>
                  <span className="preview">{m.preview}</span>
                </button>
                {/* On hover, for a pointer; the boxes and the reader do the same */}
                <span className="row-actions">
                  {folder === 'inbox' ? (
                    <>
                      {rowButton(toTrash)}
                      {rowButton(toSpam)}
                      {/* Once the message is parsed, as in the reader */}
                      {m.state !== MESSAGE_QUEUED && (
                        <KeepButton
                          variant="bare"
                          name={title}
                          kept={m.kept}
                          onClick={() => start(keepOne(m), [m.uid])}
                        />
                      )}
                      {rowButton(unread ? markRead : markUnread)}
                    </>
                  ) : (
                    actions.map(rowButton)
                  )}
                </span>
              </SwipeRow>
            )
          })}
        </ul>
        {cursor.length > 0 && (
          <IconButton
            className="more"
            label={activeQuery ? 'Keep searching' : 'Older mail'}
            icon="chevronDown"
            // A read, not a change: it shows nothing under way
            onClick={() => {
              load(cursor, true, activeQuery)
            }}
          />
        )}
      </section>
      {selected ? (
        <Reader
          principal={principal}
          shared={shared}
          key={selected.uid.toString()}
          backend={backend}
          summary={selected}
          storedFlags={open!.flags}
          touched={touched}
          actions={actions}
          onSpam={
            folder === 'inbox'
              ? (read) => judge([selected.uid], 'spam', read)
              : undefined
          }
          onStar={() => flag([selected.uid], ...starring(selected.flags))}
          onKeep={
            // Mail still arriving is kept once it is parsed, not before
            folder === 'inbox' && selected.state !== MESSAGE_QUEUED
              ? () => keep([selected.uid], !selected.kept)
              : undefined
          }
          onInvitation={
            folder === 'spam'
              ? undefined
              : () => backend.mail_cal_add(selected.uid)
          }
          more={readerMore(selected.uid)}
          onReply={onReply}
          onFlags={(set, clear) => updateFlags([selected.uid], set, clear)}
          onSeen={() => storeFlags([selected.uid], FLAG_SEEN, 0n)}
          onRefused={refused}
          onBack={() => setSelected(null)}
        />
      ) : (
        <div className="reader empty">Select a message to read it.</div>
      )}
    </Split>
  )
}
