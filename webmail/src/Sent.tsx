import { useCallback, useEffect, useMemo, useRef, useState } from 'react'

import {
  errorText,
  OUTBOX_ACCEPTED,
  OUTBOX_QUEUED,
  OUTBOX_REJECTED,
  OUTBOX_SENDING,
  OUTBOX_UNKNOWN,
  type Mailbox,
  type Retention,
  type OutboxMessage,
  type OutboxSummary,
} from './api'
import { attempt, BATCH, inBatches, MAX_BATCH } from './batch'
import { usePhone } from './AppBar'
import { BackButton, IconButton, KeepButton, keepLabel } from './Buttons'
import {
  ListBar,
  RowPick,
  useSelectMode,
  useTicks,
  type BulkAction,
} from './Bulk'
import { formatNs, memberName, messages, noteOf, shown, was } from './format'
import { Icon } from './Icon'
import { useInstant, useListRefusal, useRefusal } from './Instant'
import { MessageBody } from './MessageBody'
import { ExpiryMark, RetentionLine } from './Retention'
import { frameBody, saveFile } from './mime'
import { Split } from './Splitter'
import { SwipeRow, type SwipeAction } from './Swipe'
import type { SwipeChoice, Swipes } from './SwipeSettings'
import type { Toast } from './Toast'

const REFRESH_MS = 5_000
// What deletions did, as the canister replied: the mail it deleted, and the
// mail it skipped, being sent or deleted already, which the page cannot tell
// apart
type Deleted = { deleted: number; skipped: number }

const deletedText = ({ deleted, skipped }: Deleted) =>
  noteOf(
    [
      [deleted, 'deleted'],
      [
        skipped,
        `could not be deleted: ${skipped === 1 ? 'it is' : 'they are'} ` +
          `being sent, or ${was(skipped)} deleted already`,
      ],
    ],
    '1 sent message',
    'sent messages'
  )

// For good, in parts the canister takes, adding up what it did
async function deleteSent(
  backend: Mailbox,
  ids: bigint[],
  done: Deleted,
  gone: Set<bigint>
): Promise<void> {
  const { error } = await inBatches(
    ids,
    async (part) => {
      const deleted = await backend.mail_outbox_delete_many(part)
      done.deleted += deleted.length
      for (const id of deleted) gone.add(id)
      done.skipped += part.length - deleted.length
    },
    MAX_BATCH
  )
  if (error) throw error
}

// Whether to keep a message for ever, or, once confirmed, no longer: past
// Sent's window it is then deleted for good
const keepAsked = (kept: boolean) =>
  !kept ||
  window.confirm(
    'Stop keeping this message? Once it is older than Sent keeps mail, it is deleted for good, which may be at once.'
  )

// The message as kept for ever or not, when it is message `id`
const keptAs = (m: OutboxSummary, id: bigint, kept: boolean): OutboxSummary =>
  m.id === id ? { ...m, kept, expires_ns: kept ? [] : m.expires_ns } : m

function stateLabel(state: bigint): string {
  switch (state) {
    case OUTBOX_QUEUED:
      return 'Waiting to send'
    case OUTBOX_SENDING:
      return 'Sending'
    case OUTBOX_ACCEPTED:
      return 'Accepted for delivery'
    case OUTBOX_REJECTED:
      return 'Not sent'
    case OUTBOX_UNKNOWN:
      return 'Outcome unknown'
    default:
      return ''
  }
}

const failuresOf = (m: OutboxSummary) => m.failures[0] ?? []

// As the mail server compares addresses: only the case of A to Z is ignored
const folded = (address: string) =>
  address.replace(/[A-Z]/g, (letter) => letter.toLowerCase())

// The state, and that a message accepted for delivery did not reach everyone
function statusOf(m: OutboxSummary): string {
  const bounced = new Set(
    failuresOf(m)
      .filter((f) => f.kind === 'bounced')
      .map((f) => folded(f.address))
  )
  if (m.state !== OUTBOX_ACCEPTED || bounced.size === 0)
    return stateLabel(m.state)
  return [...m.to, ...m.cc, ...m.bcc].every((a) => bounced.has(folded(a)))
    ? 'Not delivered'
    : 'Not delivered to everyone'
}

function Details({
  backend,
  summary,
  sentBy,
  onChanged,
  onKeep,
  onRefused,
  onUsage,
  onBack,
}: {
  backend: Mailbox
  summary: OutboxSummary
  sentBy: string | null // which member sent it, in a mailbox others share
  onChanged: () => void
  onKeep: () => Promise<void> // keeps it for ever, or no longer, shown at once
  onRefused: (text: string) => void // for a refusal once the reader is gone
  onUsage: () => void // the mailbox's usage changed
  onBack: () => void // to the list, at phone width
}) {
  const [message, setMessage] = useState<OutboxMessage | null>(null)
  const [error, setError] = useState('')
  // Built once per message: it parses the message
  const framed = useMemo(
    () => (message ? frameBody(message.html_body, []) : null),
    [message]
  )

  useEffect(() => {
    setMessage(null)
    backend
      .mail_outbox_get(summary.id)
      .then(setMessage, (e) => setError(errorText(e)))
  }, [backend, summary.id])

  const resend = async () => {
    const warning =
      summary.state === OUTBOX_UNKNOWN
        ? 'It is not known whether this message went out. If it did, the recipient will get it twice. Send it again?'
        : 'Send this message again?'
    if (!window.confirm(warning)) return
    try {
      await backend.mail_outbox_resend(summary.id)
      onChanged()
    } catch (e) {
      setError(errorText(e))
    }
  }

  const remove = async () => {
    const waiting =
      summary.state === OUTBOX_QUEUED
        ? ' Mail waiting to be sent is deleted and not sent.'
        : ''
    if (!window.confirm(`Delete this message permanently?${waiting}`)) return
    try {
      await backend.mail_outbox_delete(summary.id)
      onUsage()
      onChanged()
    } catch (e) {
      setError(errorText(e))
    }
  }

  // It leaves the message's own error, which this must not clear
  const refused = useRefusal((text) => text && setError(text), onRefused)
  const keep = () => {
    if (keepAsked(summary.kept)) attempt(onKeep, refused)
  }

  const canResend =
    summary.state === OUTBOX_REJECTED || summary.state === OUTBOX_UNKNOWN
  const [retry] = summary.retry_ns
  const failures = failuresOf(summary)
  const subject = shown(summary.subject) || '(no subject)'
  const phone = usePhone()

  return (
    <article className="reader">
      {/* At phone width, the bar along the top */}
      <div className={phone ? 'toolbar appbar' : 'toolbar'}>
        <BackButton onClick={onBack} />
        {phone && <strong className="toolbar-title">{subject}</strong>}
        {canResend && (
          <IconButton
            variant="primary"
            label="Send again"
            icon="send"
            onClick={resend}
          />
        )}
        <KeepButton kept={summary.kept} onClick={keep} />
        <IconButton
          variant="danger"
          label="Delete"
          icon="trash"
          onClick={remove}
          disabled={summary.state === OUTBOX_SENDING}
        />
      </div>
      {error && (
        <p className="error" role="alert">
          {error}
        </p>
      )}
      <h2>{subject}</h2>
      <p className="status" data-testid="outbox-state">
        {statusOf(summary)}
      </p>
      {retry !== undefined && (
        <>
          <p className="hint">{shown(summary.last_error)}</p>
          <p className="hint">
            This message is tried again by itself, next at {formatNs(retry)}. If
            it still cannot be sent after three days, it is shown as not sent.
          </p>
        </>
      )}
      {summary.state === OUTBOX_ACCEPTED && failures.length === 0 && (
        <p className="hint">
          The mail service accepted this message. Delivery itself is not
          reported.
        </p>
      )}
      {failures.length > 0 && (
        <ul className="warning" aria-label="Delivery problems">
          {failures.map((f) => (
            <li key={`${f.address} ${f.kind}`}>
              {f.kind === 'bounced'
                ? `Could not be delivered to ${shown(f.address)}`
                : `${shown(f.address)} marked it as spam`}
              {f.reason && `: ${shown(f.reason)}`}
            </li>
          ))}
        </ul>
      )}
      {summary.state === OUTBOX_UNKNOWN && (
        <p className="warning" role="status">
          This message may or may not have been sent. Check with the recipient
          before sending it again.
        </p>
      )}
      {summary.last_error && summary.state === OUTBOX_REJECTED && (
        <p className="error">{shown(summary.last_error)}</p>
      )}
      <dl className="headers">
        {sentBy !== null && (
          <>
            <dt>Sent by</dt>
            <dd data-testid="sent-by">{sentBy}</dd>
          </>
        )}
        <dt>To</dt>
        <dd>{shown(summary.to.join(', '))}</dd>
        {summary.cc.length > 0 && (
          <>
            <dt>Cc</dt>
            <dd>{shown(summary.cc.join(', '))}</dd>
          </>
        )}
        {summary.bcc.length > 0 && (
          <>
            <dt>Bcc</dt>
            <dd>{shown(summary.bcc.join(', '))}</dd>
          </>
        )}
      </dl>
      {message && message.attachments.length > 0 && (
        <ul className="attachments" aria-label="Attachments">
          {message.attachments.map((file, index) => {
            const name = shown(file.filename) || 'attachment'
            return (
              <li key={index}>
                <button
                  onClick={() => saveFile(name, Uint8Array.from(file.content))}
                >
                  {name} ({Math.ceil(file.content.length / 1024)} KB)
                </button>
              </li>
            )
          })}
        </ul>
      )}
      {framed && <MessageBody framed={framed} />}
    </article>
  )
}

export function Sent({
  backend,
  principal,
  shared,
  refresh,
  onRefresh,
  notify,
  onUsage,
  onRetention,
  retention,
  swipes,
}: {
  backend: Mailbox
  principal: string // the reader's own
  shared: boolean // the mailbox has other members
  // Changes after a send or a Refresh: the list reloads, also while older
  // mail is shown
  refresh: number
  onRefresh: () => void // the list and the mailboxes' counts again
  notify: (toast: Toast) => void
  onUsage: () => void // the mailbox's usage changed
  onRetention: () => void // to the Retention page
  retention: Retention | null // how long each box keeps mail
  swipes: Swipes // what a swipe to each side does, on a touch screen
}) {
  // As the canister gave them; `items` has the changes under way too
  const [stored, setItems] = useState<OutboxSummary[]>([])
  const { show, change } = useInstant<OutboxSummary>((m) => m.id)
  const items = stored.map(show)
  const [cursor, setCursor] = useState<[] | [bigint]>([])
  const [selectedId, setSelectedId] = useState<bigint | null>(null)
  // The messages ticked for an action on all of them. Mail being sent cannot
  // be deleted, so it is not ticked.
  const ticks = useTicks(
    items.filter((m) => m.state !== OUTBOX_SENDING).map((m) => m.id)
  )
  const select = useSelectMode(ticks)
  // The list's own error, which a reload clears, and an action's refusal
  const [error, setError] = useState('')
  const [actionError, setActionError] = useState('')
  // Replies can arrive out of order, and only the newest may be shown
  const latestLoad = useRef(0)
  // Keeps changed here, by message, with the latest load started before each
  const keptSince = useRef(new Map<bigint, { kept: boolean; load: number }>())
  // A reply to load `request`, with each keep changed here after it started
  const withKeeps = (list: OutboxSummary[], request: number) =>
    list.map((m) => {
      const keep = keptSince.current.get(m.id)
      if (!keep) return m
      // A load started after the keep: the canister's own from now on, also
      // where another member changed it since
      if (keep.load < request) {
        keptSince.current.delete(m.id)
        return m
      }
      return keptAs(m, m.id, keep.kept)
    })
  const olderShown = useRef(false)
  // The first page is loading: Older mail waits, or it would drop that load
  const loading = useRef(false)
  // A first-page load failed, as after a send: refreshes try it again until
  // one succeeds, also while older mail is shown
  const failed = useRef(false)

  const load = useCallback(async () => {
    const request = ++latestLoad.current
    loading.current = true
    try {
      const page = await backend.mail_outbox_list({ cursor: [], limit: 50n })
      if (request !== latestLoad.current) return
      olderShown.current = false
      failed.current = false
      setItems(withKeeps(page.items, request))
      setCursor(page.cursor)
      setError('')
    } catch (e) {
      if (request !== latestLoad.current) return
      setError(errorText(e))
      failed.current = true
    } finally {
      if (request === latestLoad.current) loading.current = false
    }
  }, [backend])

  useEffect(() => {
    load()
    // Refreshing replaces the list with its first page, so not while reading older mail
    const timer = window.setInterval(() => {
      // One at a time: a load slower than this would otherwise be replaced
      // by the next before its reply could show
      if (loading.current) return
      if (!olderShown.current || failed.current) load()
    }, REFRESH_MS)
    return () => window.clearInterval(timer)
  }, [load, refresh])

  const older = async () => {
    if (loading.current) return
    const request = ++latestLoad.current
    try {
      const page = await backend.mail_outbox_list({ cursor, limit: 50n })
      if (request !== latestLoad.current) return
      olderShown.current = true
      setItems((previous) => [...previous, ...withKeeps(page.items, request)])
      setCursor(page.cursor)
    } catch (e) {
      if (request === latestLoad.current) setError(errorText(e))
    }
  }

  // The messages given, or all of them, for good once confirmed. Mail
  // waiting to be sent is then never sent, and mail being sent is kept, as
  // the canister replies. The note says what it did, also before a refusal,
  // which shows at once while the list loads again. Each message asked for
  // is unticked, so one kept does not come back ticked.
  const question = (ids: bigint[] | 'all') => {
    const waiting =
      ids !== 'all' &&
      items.some((m) => m.state === OUTBOX_QUEUED && ids.includes(m.id))
    return ids === 'all'
      ? 'Delete every message in Sent for good? Mail waiting to be sent ' +
          'is deleted and not sent; mail being sent is kept.'
      : `Delete ${messages(ids.length, 'this sent message', 'sent messages')} for good?` +
          (waiting ? ' Mail waiting to be sent is deleted and not sent.' : '')
  }
  // asked: the question was asked already, as before a swipe. How many it
  // deleted.
  const remove = async (
    ids: bigint[] | 'all',
    asked = false
  ): Promise<number> => {
    if (!asked && !window.confirm(question(ids))) return 0
    const done: Deleted = { deleted: 0, skipped: 0 }
    const gone = new Set<bigint>()
    let all = ids === 'all' ? [] : ids
    try {
      if (ids === 'all') {
        // Every page first, then the deletes in the canister's largest parts
        let at: [] | [bigint] = []
        do {
          const page = await backend.mail_outbox_list({
            cursor: at,
            limit: BigInt(BATCH),
          })
          all = [...all, ...page.items.map((m) => m.id)]
          at = page.cursor
        } while (at.length > 0)
      }
      await deleteSent(backend, all, done, gone)
    } finally {
      // Gone from the list at once, so that a reply the next load throws
      // away, as when older mail is shown first, cannot keep them
      if (gone.size > 0) setItems((list) => list.filter((m) => !gone.has(m.id)))
      ticks.untick(new Set(all))
      if (done.deleted + done.skipped > 0) {
        notify({ text: deletedText(done) })
      }
      if (done.deleted > 0) onUsage()
      load()
    }
    return done.deleted
  }

  const act = (run: () => Promise<unknown>) => attempt(run, setActionError)
  const selected = items.find((m) => m.id === selectedId) ?? null
  const phone = usePhone()
  const refused = useListRefusal(
    phone && selected !== null,
    setActionError,
    notify
  )

  // Keeps a row's message for ever, or stops, as its reader does
  const keepRow = (m: OutboxSummary) => {
    if (keepAsked(m.kept)) attempt(() => keep(m), refused)
  }

  // A swipe's action on a row, by the member's choice, where Sent has it:
  // Trash deletes for good, once asked, and Keep for ever; none while
  // messages are being selected, or on mail being sent
  const swipeAction = (
    choice: SwipeChoice,
    m: OutboxSummary
  ): SwipeAction | undefined => {
    if (select.selecting || m.state === OUTBOX_SENDING) return undefined
    if (choice === 'trash')
      return {
        label: 'Delete',
        icon: 'trash',
        tone: 'danger',
        leaves: true,
        ask: question([m.id]),
        run: async () => {
          let deleted = 0
          await act(async () => {
            deleted = await remove([m.id], true)
          })
          return deleted > 0
        },
      }
    if (choice === 'keep')
      return {
        label: keepLabel(m.kept),
        icon: 'keep',
        tone: 'accent',
        leaves: false,
        run: async () => {
          keepRow(m)
          return false
        },
      }
    return undefined
  }

  // Keeps a message for ever, or no longer, shown at once
  const keep = (m: OutboxSummary) =>
    change(
      [m.id],
      'kept',
      (now) => keptAs(now, m.id, !m.kept),
      async () => {
        await backend.mail_outbox_keep(m.id, !m.kept)
        showKept(m.id, !m.kept)
      }
    )

  // Once kept, or no longer, without a reload. A list reply that was on its
  // way holds the message as it was: the keep stays over it, and over any
  // reply to a load that started before it.
  const showKept = (id: bigint, kept: boolean) => {
    keptSince.current.set(id, { kept, load: latestLoad.current })
    setItems((previous) => previous.map((m) => keptAs(m, id, kept)))
  }

  const deleteTicked: BulkAction = {
    label: 'Delete',
    icon: 'trash',
    danger: true,
    run: () => act(() => remove(ticks.ticked)),
  }
  const emptySent: BulkAction = {
    label: 'Empty Sent',
    icon: 'trash',
    danger: true,
    run: () => act(() => remove('all')),
  }

  return (
    <Split reading={selected !== null}>
      <section
        className={select.on ? 'list selecting' : 'list'}
        aria-label="Sent mail"
      >
        {/* The page's bar, or the selection bar */}
        <ListBar
          select={select}
          ticks={ticks}
          actions={[deleteTicked]}
          listed={items.length > 0}
          empty={emptySent}
          reading={selected !== null}
          onRefresh={onRefresh}
        />
        <RetentionLine
          retention={retention}
          box="sent"
          onChange={onRetention}
        />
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
        {items.length === 0 && !error && (
          <p className="hint">Nothing sent yet.</p>
        )}
        <ul>
          {items.map((m) => {
            const title = shown(m.subject) || '(no subject)'
            const sending = m.state === OUTBOX_SENDING
            return (
              <SwipeRow
                key={m.id.toString()}
                className="message-row"
                left={swipeAction(swipes.left, m)}
                right={swipeAction(swipes.right, m)}
              >
                <RowPick
                  ticks={ticks}
                  id={m.id}
                  name={title}
                  disabled={sending}
                />
                <button
                  className="message"
                  aria-current={selectedId === m.id}
                  {...select.row(m.id, () => setSelectedId(m.id))}
                >
                  <span className="who">
                    {shown(m.to.concat(m.cc, m.bcc).join(', '))}
                  </span>
                  <span className="subject">
                    {title}
                    {m.attachments > 0n ? (
                      <Icon name="paperclip" label="Has attachments" />
                    ) : null}
                  </span>
                  <span className="preview">
                    <ExpiryMark
                      kept={m.kept}
                      expires={m.expires_ns}
                      box="sent"
                    />
                    {statusOf(m)}
                  </span>
                </button>
                {/* On hover, for a pointer, as in the Inbox */}
                {!sending && (
                  <span className="row-actions">
                    <IconButton
                      variant="bare"
                      label="Delete"
                      name={title}
                      icon="trash"
                      onClick={() => act(() => remove([m.id]))}
                    />
                    <KeepButton
                      variant="bare"
                      name={title}
                      kept={m.kept}
                      onClick={() => keepRow(m)}
                    />
                  </span>
                )}
              </SwipeRow>
            )
          })}
        </ul>
        {cursor.length > 0 && (
          <IconButton
            className="more"
            label="Older mail"
            icon="chevronDown"
            // A read, not a change: it shows nothing under way
            onClick={() => {
              older()
            }}
          />
        )}
      </section>
      {selected ? (
        <Details
          key={selected.id.toString()}
          backend={backend}
          summary={selected}
          onKeep={() => keep(selected)}
          onRefused={refused}
          sentBy={
            shared || selected.sent_by.toText() !== principal
              ? memberName(
                  selected.sent_by.toText(),
                  selected.sent_by_name,
                  principal
                )
              : null
          }
          onChanged={() => {
            // A change made from the reader went through: a refusal shown
            // over the list no longer applies
            setActionError('')
            setSelectedId(null)
            load()
          }}
          onUsage={onUsage}
          onBack={() => setSelectedId(null)}
        />
      ) : (
        <div className="reader empty">Select a message to see its status.</div>
      )}
    </Split>
  )
}
