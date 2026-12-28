import { useCallback, useEffect, useRef, useState } from 'react'

import { errorText, type Leaving, type Mailbox, type Retention } from './api'
import { ChangeForm } from './Busy'
import { IconButton } from './Buttons'
import { messages } from './format'
import { Icon } from './Icon'

// The boxes, the field of each in Retention, and what happens at its end
export type Box = 'inbox' | 'sent' | 'spam' | 'trash'
const BOXES: {
  box: Box
  name: string
  field: keyof Retention
  then: string // what happens to the mail at the end of the window
  verb: string // the same, on a message's clock
}[] = [
  {
    box: 'inbox',
    name: 'Inbox',
    field: 'inbox_days',
    then: 'moves to Trash',
    verb: 'Moves to Trash',
  },
  ...(
    [
      ['sent', 'Sent', 'sent_days'],
      ['spam', 'Spam', 'spam_days'],
      ['trash', 'Trash', 'trash_days'],
    ] as const
  ).map(([box, name, field]) => ({
    box,
    name,
    field,
    then: 'is deleted',
    verb: 'Deleted',
  })),
]
const boxOf = (box: Box) => BOXES.find((b) => b.box === box)!

// The choices offered, in days; 0 keeps mail for ever. A value set elsewhere
// is offered too.
const CHOICES = [1n, 3n, 7n, 14n, 30n, 90n, 365n, 0n]
const daysText = (days: bigint) =>
  days === 0n ? 'Keep for ever' : messages(Number(days), '1 day', 'days')

const DAY_MS = 86_400_000
// A message shows when it goes once that is this close
const SOON_MS = 3 * DAY_MS

// The mailbox's windows, read once for each mailbox shown; null until read,
// or when they cannot be. The setter takes what the Retention page saved.
export function useRetention(
  backend: Mailbox | undefined
): [Retention | null, (saved: Retention) => void] {
  const [retention, setRetention] = useState<Retention | null>(null)
  useEffect(() => {
    setRetention(null)
    if (!backend) return
    let current = true
    backend.mail_retention().then(
      (r) => current && setRetention(r),
      () => current && setRetention(null)
    )
    return () => {
      current = false
    }
  }, [backend])
  return [retention, setRetention]
}

// How long until `ms` from now, in hours below a day, else in days
function remaining(ms: number): string {
  return ms < DAY_MS
    ? messages(Math.max(1, Math.ceil(ms / 3_600_000)), '1 hour', 'hours')
    : messages(Math.ceil(ms / DAY_MS), '1 day', 'days')
}

// In a list row: kept for ever, else the clock of a message about to go
export function ExpiryMark({
  kept,
  expires,
  box,
}: {
  kept: boolean
  expires: [] | [bigint] | undefined
  box: Box
}) {
  return kept ? (
    <span className="expiry" title="Kept for ever">
      <Icon name="keep" label="Kept for ever" />
    </span>
  ) : (
    <ExpiryBadge expires={expires} box={box} />
  )
}

// On a message whose window ends within 3 days: when it moves to Trash or is
// deleted. Under a day it shows as a warning. The cleanup runs daily, so
// mail past its time may still be listed for a while.
function ExpiryBadge({
  expires,
  box,
}: {
  expires: [] | [bigint] | undefined
  box: Box
}) {
  if (!expires || expires.length === 0) return null
  const left = Number(expires[0] / 1_000_000n) - Date.now()
  if (left > SOON_MS) return null
  const { verb } = boxOf(box)
  const text = left <= 0 ? `${verb} soon` : `${verb} in ${remaining(left)}`
  return (
    <span className={left < DAY_MS ? 'expiry soon' : 'expiry'} title={text}>
      <Icon name="clock" label={text} />
    </span>
  )
}

// Where members can keep a message for ever: the Inbox and Sent
const keeps = (box: Box) =>
  box === 'inbox' || box === 'sent' ? ', unless kept' : ''

// Above a folder's list: how long it keeps mail, with a way to change that
export function RetentionLine({
  retention,
  box,
  onChange,
}: {
  retention: Retention | null
  box: Box
  onChange: () => void // to the Retention page
}) {
  if (!retention) return null
  const { field, then } = boxOf(box)
  const days = retention[field]
  return (
    <p className="hint retention-line">
      {days === 0n
        ? 'Mail here is kept for ever.'
        : `Mail here ${then} after ${daysText(days)}${keeps(box)}.`}{' '}
      <IconButton
        variant="bare"
        label="Change how long this box keeps mail"
        icon="clock"
        onClick={onChange}
      />
    </p>
  )
}

// What to ask before a save that moves or deletes mail there is now: how much
// of each box, how old and where it goes. '' when all of it stays.
function saveQuestion(draft: Retention, leaving: Leaving): string {
  const going = BOXES.filter(({ box }) => leaving[box] > 0n)
  if (going.length === 0) return ''
  const lines = going.map(({ box, name, field }) => {
    const count = Number(leaving[box])
    const one = count === 1
    const goes =
      box === 'inbox'
        ? one
          ? 'moves to Trash'
          : 'move to Trash'
        : one
          ? 'is deleted for good'
          : 'are deleted for good'
    return `${name}: ${messages(count, '1 message')} older than ${daysText(draft[field])} ${goes}.`
  })
  return ['Save these times? This starts at once:', ...lines].join('\n')
}

// How long each box keeps mail, for every member of the mailbox
export function RetentionSettings({
  backend,
  onSaved,
}: {
  backend: Mailbox
  onSaved: (saved: Retention) => void // for the folders' lines and clocks
}) {
  const [saved, setSaved] = useState<Retention | null>(null)
  const [draft, setDraft] = useState<Retention | null>(null)
  const [error, setError] = useState('')
  const [busy, setBusy] = useState(false)
  const [note, setNote] = useState('')

  // Whether this mailbox's page is still open: the question never shows over
  // another, and mail that would go then stays
  const open = useRef(false)
  useEffect(() => {
    open.current = true
    return () => {
      open.current = false
    }
  }, [])

  const load = useCallback(async () => {
    try {
      const r = await backend.mail_retention()
      setSaved(r)
      setDraft(r)
      setError('')
    } catch (e) {
      setError(errorText(e))
    }
  }, [backend])

  useEffect(() => {
    load()
  }, [load])

  const changed =
    saved && draft && BOXES.some(({ field }) => saved[field] !== draft[field])

  const save = async () => {
    if (!draft) return
    setBusy(true)
    try {
      const leaving = await backend.mail_retention_preview(draft)
      const question = saveQuestion(draft, leaving)
      if (question && !(open.current && window.confirm(question))) return
      await backend.mail_retention_set(draft)
      setSaved(draft)
      onSaved(draft)
      setError('')
      setNote('Saved.')
    } catch (e) {
      setError(errorText(e))
    } finally {
      setBusy(false)
    }
  }

  return (
    <section className="blocked retention" aria-label="Retention">
      <h2>Retention</h2>
      <p className="hint">
        How long each box keeps mail, for everyone in this mailbox. Inbox mail
        then moves to Trash; mail in Sent, Spam and Trash is deleted for good.
        Mail about to go shows a clock. Keep for ever exempts a message in the
        Inbox or Sent; moving it to Trash or Spam ends that.
      </p>
      {error && (
        <p className="error" role="alert">
          {error}
        </p>
      )}
      {draft && (
        <ChangeForm onSubmit={save}>
          <ul className="members">
            {BOXES.map(({ box, name, field, then }) => {
              const choices = CHOICES.includes(draft[field])
                ? CHOICES
                : [...CHOICES, draft[field]]
              return (
                <li key={box}>
                  <label className="blocked-address" htmlFor={`keep-${box}`}>
                    {name}
                  </label>
                  <select
                    id={`keep-${box}`}
                    value={draft[field].toString()}
                    onChange={(e) => {
                      setNote('')
                      setDraft({ ...draft, [field]: BigInt(e.target.value) })
                    }}
                  >
                    {choices.map((days) => (
                      <option key={days.toString()} value={days.toString()}>
                        {daysText(days)}
                      </option>
                    ))}
                  </select>
                  <span className="hint">
                    {draft[field] === 0n ? 'kept' : `then it ${then}`}
                  </span>
                </li>
              )
            })}
          </ul>
          <div className="row">
            <IconButton
              type="submit"
              variant="primary"
              label="Save"
              icon="check"
              disabled={!changed || busy}
            />
            {note && (
              <p className="hint" role="status">
                {note}
              </p>
            )}
          </div>
        </ChangeForm>
      )}
    </section>
  )
}
