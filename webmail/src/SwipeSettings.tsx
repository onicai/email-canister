// What a swipe to each side does in a mail list, as each member chooses in
// the account menu's "Swipe actions…". Each folder applies the choice where
// it can: in Spam, Spam is "Not spam"; Keep forever only where retention
// allows it, the Inbox and Sent; Sent has no Spam or Mark read. Trash and the
// calendar have no swipes.

import { useCallback, useEffect, useRef, useState } from 'react'

import type { Backend } from './api'
import { BusyNote, Spinner, useChange, useSteady } from './Busy'
import { IconButton } from './Buttons'
import { focusMenu } from './Drawer'
import { useModal } from './modal'
import { store, stored } from './storage'

export type SwipeChoice = 'trash' | 'spam' | 'keep' | 'read' | 'none'
export type Swipes = { left: SwipeChoice; right: SwipeChoice }

const DEFAULT_SWIPES: Swipes = { left: 'trash', right: 'spam' }

const SWIPE_CHOICES: [SwipeChoice, string][] = [
  ['trash', 'Trash'],
  ['spam', 'Spam'],
  ['keep', 'Keep forever'],
  ['read', 'Mark read or unread'],
  ['none', 'None'],
]

const isChoice = (value: unknown): value is SwipeChoice =>
  SWIPE_CHOICES.some(([choice]) => choice === value)

// A stored pair, or the default for anything else
function swipesOf(left: unknown, right: unknown): Swipes {
  return {
    left: isChoice(left) ? left : DEFAULT_SWIPES.left,
    right: isChoice(right) ? right : DEFAULT_SWIPES.right,
  }
}

// In the canister's numbering (mail_swipes): 0 Trash, 1 Spam, 2 Keep for
// ever, 3 Mark read or unread, 4 none
const choiceOf = (n: bigint): unknown => SWIPE_CHOICES[Number(n)]?.[0]
const numberOf = (choice: SwipeChoice) =>
  BigInt(SWIPE_CHOICES.findIndex(([value]) => value === choice))

// Each member's choices made in this page and their writes, one after
// another: a read of the stored choice waits for that member's writes before
// it, and gives way to a choice made since it started. Another member's
// pending write holds nothing up.
const queues = new Map<string, { made: number; writes: Promise<void> }>()
const queueOf = (key: string | null) => {
  const name = key ?? ''
  let queue = queues.get(name)
  if (!queue) {
    queue = { made: 0, writes: Promise.resolve() }
    queues.set(name, queue)
  }
  return queue
}

// The signed-in member's choice, which the canister keeps for them, and the
// way to change it: shown at once, then stored. This browser keeps a copy,
// shown until the stored choice is read, and kept when it cannot be. The
// promise fails when the choice could not be stored; the lists follow it
// until the next load. Also whether the stored choice was read: only then
// can it change, as a change made from this browser's copy would store the
// copy's other side.
export type SwipesRead = 'reading' | 'read' | 'failed'

export function useSwipes(
  backend: Backend | null,
  principal: string | undefined
): [Swipes, (next: Swipes) => Promise<void>, SwipesRead, () => void] {
  const key = principal ? `swipes:${principal}` : null
  const copy = useCallback(() => {
    try {
      const kept = JSON.parse((key && stored(key)) || '{}')
      return swipesOf(kept?.left, kept?.right)
    } catch {
      return DEFAULT_SWIPES
    }
  }, [key])
  const [swipes, setSwipes] = useState(copy)
  useEffect(() => setSwipes(copy()), [copy])
  // Each read again, after one that failed
  const [attempt, setAttempt] = useState(0)
  // The last read's end, for the backend and member it was for
  const [ended, setEnded] = useState<{
    backend: Backend
    key: string | null
    attempt: number
    read: SwipesRead
  } | null>(null)
  useEffect(() => {
    if (!backend) return
    let live = true
    const queue = queueOf(key)
    const before = queue.made
    queue.writes
      .then(() => backend.mail_swipes())
      .then((read): SwipesRead => {
        // A choice made since is the one shown and kept
        if (!live || queue.made !== before) return 'read'
        const chosen = swipesOf(choiceOf(read.left), choiceOf(read.right))
        setSwipes(chosen)
        if (key) store(key, JSON.stringify(chosen))
        return 'read'
      })
      // Also a reply that is no answer: this browser's copy stays
      .catch((): SwipesRead => 'failed')
      .then((read) => {
        if (live) setEnded({ backend, key, attempt, read })
      })
    return () => {
      live = false
    }
  }, [backend, key, attempt])
  const choose = useCallback(
    (next: Swipes) => {
      const queue = queueOf(key)
      queue.made += 1
      setSwipes(next)
      if (key) store(key, JSON.stringify(next))
      if (!backend) return Promise.resolve()
      const saved = queue.writes.then(() =>
        backend.mail_swipes_set({
          left: numberOf(next.left),
          right: numberOf(next.right),
        })
      )
      queue.writes = saved.catch(() => {})
      return saved
    },
    [backend, key]
  )
  const read: SwipesRead = !backend
    ? 'read'
    : ended?.backend === backend &&
        ended.key === key &&
        ended.attempt === attempt
      ? ended.read
      : 'reading'
  // Reads the stored choice again, when it could not be read
  const retry = useCallback(() => {
    if (read === 'failed') setAttempt((n) => n + 1)
  }, [read])
  return [swipes, choose, read, retry]
}

export function SwipeDialog({
  swipes,
  ready,
  onChoose,
  onClose,
}: {
  swipes: Swipes
  ready: SwipesRead // only a choice read can change
  onChoose: (next: Swipes) => Promise<void> // ends once it is stored
  onClose: () => void
}) {
  const box = useRef<HTMLDialogElement>(null)
  useModal(box, focusMenu)
  const [busy, track] = useChange()
  const saving = useSteady(busy)
  const first = useRef<HTMLSelectElement>(null)
  // The first choice, once it can change after the dialog opened waiting
  const waited = useRef(ready !== 'read')
  useEffect(() => {
    if (ready === 'read' && waited.current) {
      waited.current = false
      first.current?.focus()
    }
  }, [ready])

  const side = (key: keyof Swipes, label: string) => (
    <label>
      {label}
      <select
        ref={key === 'left' ? first : undefined}
        value={swipes[key]}
        disabled={ready !== 'read'}
        onChange={(e) =>
          track(onChoose({ ...swipes, [key]: e.target.value as SwipeChoice }))
        }
      >
        {SWIPE_CHOICES.map(([value, name]) => (
          <option key={value} value={value}>
            {name}
          </option>
        ))}
      </select>
    </label>
  )

  return (
    <dialog
      ref={box}
      className="export-dialog swipe-dialog"
      aria-label="Swipe actions"
      onClose={onClose}
    >
      <div className="compose-bar">
        <h2>Swipe actions</h2>
        {saving && <Spinner />}
        <BusyNote />
        <IconButton
          className="bare"
          label="Close"
          icon="close"
          onClick={onClose}
        />
      </div>
      <div className="export-body">
        <p className="hint">
          On a touch screen, swipe a message in a list to the left or right. In
          Spam, Spam takes it back to the Inbox. Keep forever works in the Inbox
          and Sent.
        </p>
        {ready === 'reading' && (
          <p className="hint" role="status">
            Reading your choice…
          </p>
        )}
        {ready === 'failed' && (
          <p className="error" role="alert">
            Your choice could not be read, so it cannot be changed now. Close
            this and open it again to try once more.
          </p>
        )}
        {side('left', 'Swipe left')}
        {side('right', 'Swipe right')}
      </div>
    </dialog>
  )
}
