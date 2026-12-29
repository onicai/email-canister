// A mailbox's calendar: a month, a week or a day of its events, a form to add
// or change one, and the private link that shows it in a calendar app. Loaded
// only when opened, with the calendar libraries.

import {
  type CSSProperties,
  type ReactNode,
  useCallback,
  useEffect,
  useLayoutEffect,
  useMemo,
  useRef,
  useState,
} from 'react'

import {
  errorText,
  type CalendarEvent,
  type Mailbox,
  type MeetingRooms,
} from './api'
import { mediaQueryHook, usePhone } from './AppBar'
import { attempt } from './batch'
import { BusyNote, ChangeForm, Spinner, useChange, useSteady } from './Busy'
import { IconButton } from './Buttons'
import { shown } from './format'
import type { IconName } from './Icon'
import {
  addDays,
  buildEvent,
  dayKey,
  feedUrl,
  invalidFields,
  localDate,
  newUid,
  occurrences,
  pad,
  type Answer,
  type EventFields,
  type Guest,
  type Occurrence,
} from './ical'
import {
  type Choice,
  choiceOf,
  directLink,
  hostOf,
  meetingFor,
  openchatIdOf,
  presetChoice,
  roomChoice,
  roomsOf,
} from './meetings'
import { RoomEditor } from './MeetingRooms'
import { useModal } from './modal'
import { deployment } from './settings'
import { store, stored } from './storage'

// Seconds since 1970, and none before: the backend's times are unsigned
const seconds = (d: Date) => BigInt(Math.max(0, Math.floor(d.getTime() / 1000)))

export type View = 'month' | 'week' | 'day'

// Each view's button, and what Previous, the current one and Next move by
const VIEWS: Record<
  View,
  { label: string; icon: IconName; unit: string; current: string }
> = {
  month: {
    label: 'Month',
    icon: 'viewMonth',
    unit: 'month',
    current: 'This month',
  },
  week: { label: 'Week', icon: 'viewWeek', unit: 'week', current: 'This week' },
  day: { label: 'Day', icon: 'viewDay', unit: 'day', current: 'Today' },
}
// The view last shown, in this browser, apart at phone width: a phone opens
// on today's hours, a wider screen on the month
const viewKey = (phone: boolean) =>
  phone ? 'calendar-view-phone' : 'calendar-view'

function storedView(phone: boolean): View {
  const view = stored(viewKey(phone))
  if (view === 'month' || view === 'week' || view === 'day') return view
  return phone ? 'day' : 'month'
}

type Range = { start: Date; end: Date; days: Date[] }

// A local day `n` days after `d`'s
const dayAfter = (d: Date, n: number) =>
  new Date(d.getFullYear(), d.getMonth(), d.getDate() + n)

// `count` days from `start`, and the midnight after them
function daysFrom(start: Date, count: number): Range {
  const days = Array.from({ length: count }, (_, i) => dayAfter(start, i))
  return { start, end: dayAfter(start, count), days }
}

// The Monday on or before the day
const mondayOf = (d: Date) => dayAfter(d, -((d.getDay() + 6) % 7))

// The days a view shows around `anchor`: for a month, the six weeks from the
// Monday on or before its first day
function rangeOf(view: View, anchor: Date): Range {
  if (view === 'day') return daysFrom(anchor, 1)
  if (view === 'week') return daysFrom(mondayOf(anchor), 7)
  return daysFrom(
    mondayOf(new Date(anchor.getFullYear(), anchor.getMonth(), 1)),
    42
  )
}

// The day a view is shown from: a month's first, a week's Monday, or the day
// itself, so that each range has one
function anchorFor(view: View, d: Date): Date {
  if (view === 'month') return new Date(d.getFullYear(), d.getMonth(), 1)
  return view === 'week' ? mondayOf(d) : dayAfter(d, 0)
}

// Midnight today
const today = () => dayAfter(new Date(), 0)

// Today's date, as dayKey gives it, which moves on at midnight, also when a
// device that slept through it wakes
function useToday(): string {
  const [key, setKey] = useState(() => dayKey(new Date()))
  useEffect(() => {
    const check = () => setKey(dayKey(new Date()))
    let timer = 0
    const arm = () => {
      const now = new Date()
      timer = window.setTimeout(
        () => {
          check()
          arm()
        },
        dayAfter(now, 1).getTime() - now.getTime() + 1_000
      )
    }
    arm()
    // A timer can wait through a computer's sleep, and a tab left in front
    // is not shown again: the window's focus and a page shown from the
    // back-forward cache check too
    document.addEventListener('visibilitychange', check)
    window.addEventListener('focus', check)
    window.addEventListener('pageshow', check)
    return () => {
      window.clearTimeout(timer)
      document.removeEventListener('visibilitychange', check)
      window.removeEventListener('focus', check)
      window.removeEventListener('pageshow', check)
    }
  }, [])
  return key
}

// Whether the page is used by touch, where a target is at least 44 pixels
const useCoarse = mediaQueryHook('(pointer: coarse)')

const monthTitle = (d: Date) =>
  d.toLocaleDateString(undefined, { month: 'long', year: 'numeric' })
const dayTitle = (d: Date) =>
  d.toLocaleDateString(undefined, {
    weekday: 'long',
    day: 'numeric',
    month: 'long',
  })
const timeText = (d: Date) =>
  d.toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' })

function titleOf(view: View, anchor: Date, range: Range): string {
  if (view === 'month') return monthTitle(anchor)
  if (view === 'day')
    return anchor.toLocaleDateString(undefined, {
      weekday: 'long',
      day: 'numeric',
      month: 'long',
      year: 'numeric',
    })
  const last = range.days[range.days.length - 1]
  const first = range.start.toLocaleDateString(undefined, {
    day: 'numeric',
    month: 'short',
  })
  const end = last.toLocaleDateString(undefined, {
    day: 'numeric',
    month: 'short',
    year: 'numeric',
  })
  return `${first} – ${end}`
}

const WEEKDAYS = Array.from({ length: 7 }, (_, i) =>
  new Date(2024, 0, 1 + i).toLocaleDateString(undefined, { weekday: 'short' })
)

// The days an occurrence shows on, as day keys: an all-day event's dates,
// a timed one's local days
function daysOf(o: Occurrence, range: Range): string[] {
  const keys: string[] = []
  // Only the range's days, however long the event
  const last = Math.min(
    Math.max(o.start.getTime(), o.end.getTime() - 1),
    range.end.getTime() - 1
  )
  const first = o.start > range.start ? o.start : range.start
  for (let i = 0; i < range.days.length; ++i) {
    const day = dayAfter(first, i)
    if (day.getTime() > last) break
    keys.push(dayKey(day))
  }
  return keys
}

// A new event on the day, at the hour if given, for an hour; or all day
function newFields(date: string, hour = 9, allDay = false): EventFields {
  const lastHour = hour >= 23
  return {
    uid: newUid(),
    title: '',
    location: '',
    notes: '',
    allDay,
    startDate: date,
    startTime: `${pad(hour)}:00`,
    endDate: lastHour && !allDay ? addDays(date, 1) : date,
    endTime: lastHour ? '00:00' : `${pad(hour + 1)}:00`,
    sequence: 0,
    created: '',
    organizer: '',
    guests: [],
    meeting: null,
    stored: null,
    readOnly: false,
    invitation: null,
  }
}

const titleText = ({ title }: EventFields) => title || '(no title)'

// What became of an invitation, or nothing to say of any other event
function invitationText({ invitation }: EventFields): string | undefined {
  if (!invitation) return undefined
  const { sender, state } = invitation
  return `Invitation from ${sender}, ${state === 'accepted' ? 'accepted' : 'not answered'}.`
}

// A timed event in a week or a day, in full, as its block may cut it short.
// Its title is kept to one line: in an invitation it is a stranger's, whose
// line breaks could make a line that reads as one of ours.
function timedTooltip({ start, end, fields }: Occurrence): string {
  const time =
    end > start ? `${timeText(start)} – ${timeText(end)}` : timeText(start)
  const title = titleText(fields).replace(/\s+/g, ' ')
  return [title, time, invitationText(fields)].filter(Boolean).join('\n')
}

function chipClass({ allDay, invitation }: EventFields): string {
  const classes = ['event']
  if (allDay) classes.push('all-day')
  if (invitation) classes.push(invitation.state)
  return classes.join(' ')
}

// A timed event of a day or longer shows with the all-day ones in a week or
// a day, as a bar across its days
const DAY_MS = 86_400_000
const acrossDays = (o: Occurrence) =>
  o.fields.allDay || o.end.getTime() - o.start.getTime() >= DAY_MS

export function Calendar({
  backend,
  address,
  refresh,
  setOpenchat,
}: {
  backend: Mailbox
  address: string
  refresh: number // raised by the bar's Refresh: the range shown loads again
  // Sets the member's own OpenChat user id, which takes no mailbox
  setOpenchat: (id: string) => Promise<void>
}) {
  const phone = usePhone()
  // The view the calendar opened with, at the width it opened at
  const [view, setView] = useState(() => storedView(phone))
  // Where a view chosen here is kept: the width's it opened at, also if the
  // window is resized across the breakpoint later
  const [viewStore] = useState(() => viewKey(phone))
  const [anchor, setAnchor] = useState(() => anchorFor(view, today()))
  // The events, with the range and the change they were loaded for: a range
  // just left shows nothing rather than its events read against the new one
  const [loaded, setLoaded] = useState<{
    range: Range
    items: CalendarEvent[]
    changes: number
  } | null>(null)
  const [error, setError] = useState('')
  const [editing, setEditing] = useState<{
    fields: EventFields
    isNew: boolean
  } | null>(null)
  const [sharing, setSharing] = useState(false)
  const [settingRooms, setSettingRooms] = useState(false)
  // The meeting rooms events can name, null until they load
  const [rooms, setRooms] = useState<MeetingRooms | null>(null)
  const [roomsError, setRoomsError] = useState('')
  const latestRooms = useRef(0)
  const loadRooms = useCallback(async () => {
    const request = ++latestRooms.current
    try {
      const found = await backend.mail_meeting_rooms()
      if (request !== latestRooms.current) return
      setRooms(found)
      setRoomsError('')
    } catch (e) {
      if (request !== latestRooms.current) return
      // Rooms from before are not used: a room changed since, its invite
      // code taken off say, would still go into new events
      setRooms(null)
      setRoomsError(errorText(e))
    }
  }, [backend])
  useEffect(() => {
    loadRooms()
  }, [loadRooms, refresh])
  // Raised after a change, so that the range shown then loads again
  const [changes, setChanges] = useState(0)
  const range = useMemo(() => rangeOf(view, anchor), [view, anchor])
  const events = loaded?.range === range ? loaded.items : null
  // Events loaded before the last change show, but do not open until the
  // range has loaded again: a form would start from the old fields
  const stale = loaded?.changes !== changes

  // Only the newest load shows
  const latest = useRef(0)
  const load = useCallback(async () => {
    const request = ++latest.current
    try {
      const found: CalendarEvent[] = []
      let cursor: [] | [bigint] = []
      // Every page, however many: the backend's caps bound them
      for (;;) {
        const page = await backend.mail_cal_list({
          from: seconds(range.start),
          to: seconds(range.end),
          cursor,
          limit: 200n,
        })
        found.push(...page.items)
        cursor = page.cursor
        if (cursor.length === 0) break
      }
      if (request !== latest.current) return
      setLoaded({ range, items: found, changes })
      setError('')
    } catch (e) {
      if (request === latest.current) setError(errorText(e))
    }
  }, [backend, range, changes])

  useEffect(() => {
    load()
  }, [load, refresh])

  const { items, byDay, cut } = useMemo(() => {
    const days = new Map<string, Occurrence[]>()
    const { items, cut } = occurrences(events ?? [], range.start, range.end)
    for (const o of items) {
      for (const key of daysOf(o, range)) {
        const list = days.get(key) ?? []
        list.push(o)
        days.set(key, list)
      }
    }
    // All-day events first, then by time
    for (const list of days.values()) {
      list.sort(
        (a, b) =>
          Number(b.fields.allDay) - Number(a.fields.allDay) ||
          a.start.getTime() - b.start.getTime()
      )
    }
    return { items, byDay: days, cut }
  }, [events, range])

  const todayKey = useToday()
  const inRange = (d: Date) => d >= range.start && d < range.end
  // Moves to the view's range of the day; the same range again loads nothing
  const goTo = (d: Date, next = view) =>
    setAnchor((a) => {
      const to = anchorFor(next, d)
      return to.getTime() === a.getTime() ? a : to
    })
  // A view of today follows it to the next day at midnight: a month of
  // today, not one whose grid only shows it among the next month's days
  const [shownToday, setShownToday] = useState(todayKey)
  if (shownToday !== todayKey) {
    setShownToday(todayKey)
    if (anchorFor(view, localDate(shownToday)).getTime() === anchor.getTime())
      goTo(localDate(todayKey))
  }
  // From the anchor as it is then, so clicks before a render each move
  const shift = (n: number) =>
    setAnchor((a) =>
      view === 'month'
        ? new Date(a.getFullYear(), a.getMonth() + n, 1)
        : dayAfter(a, view === 'week' ? 7 * n : n)
    )
  const show = (next: View, d: Date) => {
    store(viewStore, next)
    setView(next)
    goTo(d, next)
  }
  const open = (o: Occurrence) =>
    setEditing({ fields: { ...o.fields }, isNew: false })
  const create = (date: string, hour?: number, allDay?: boolean) =>
    setEditing({ fields: newFields(date, hour, allDay), isNew: true })

  const chip = (o: Occurrence, key: string) => (
    <li key={key}>
      <button
        className={chipClass(o.fields)}
        title={invitationText(o.fields)}
        disabled={stale}
        onClick={() => open(o)}
      >
        {!o.fields.allDay && (
          <span className="event-time">{timeText(o.start)}</span>
        )}
        <span className="event-title">{titleText(o.fields)}</span>
      </button>
    </li>
  )

  // The day's events, or those of them `which` takes
  const chips = (key: string, which?: (o: Occurrence) => boolean) => (
    <ul>
      {(byDay.get(key) ?? [])
        .filter((o) => !which || which(o))
        .map((o, i) => chip(o, `${o.fields.uid}/${i}`))}
    </ul>
  )
  // Where a new event or another view starts: today when it is shown, as
  // the click finds it, also after midnight since the last render
  const focus = () =>
    inRange(today()) ? today() : view === 'month' ? anchor : range.start
  // At phone width, the month's days that have events, as a list below it
  const agendaDays = range.days.filter(
    (d) => d.getMonth() === anchor.getMonth() && byDay.has(dayKey(d))
  )
  const title = titleOf(view, anchor, range)
  const { unit, current } = VIEWS[view]
  const heading = (
    <h2 aria-live="polite" title={title}>
      {title}
    </h2>
  )
  const share = (
    <>
      <IconButton
        className="calendar-share"
        label="Show in a calendar app"
        icon="share"
        onClick={() => setSharing(true)}
      />
      <IconButton
        label="Meeting rooms"
        icon="video"
        onClick={() => setSettingRooms(true)}
      />
    </>
  )

  return (
    <section className="calendar" aria-label="Calendar">
      <div className="toolbar calendar-bar">
        {/* At phone width the title and the share button come first, on a
            line of their own, in the tab order as on the screen */}
        {phone && heading}
        {phone && share}
        <IconButton
          label={`Previous ${unit}`}
          icon="chevronLeft"
          onClick={() => shift(-1)}
        />
        <IconButton
          label={current}
          icon="calendar"
          onClick={() => goTo(today())}
        />
        <IconButton
          label={`Next ${unit}`}
          icon="chevronRight"
          onClick={() => shift(1)}
        />
        {!phone && heading}
        <div className="view-switch" role="group" aria-label="View">
          {(Object.keys(VIEWS) as View[]).map((v) => (
            <IconButton
              key={v}
              label={VIEWS[v].label}
              icon={VIEWS[v].icon}
              aria-pressed={view === v}
              onClick={() => show(v, focus())}
            />
          ))}
        </div>
        {/* At phone width it floats at the bottom right, as Compose does */}
        <IconButton
          className={phone ? 'fab' : undefined}
          variant="primary"
          label="New event"
          icon="plus"
          onClick={() => create(dayKey(focus()))}
        />
        {!phone && share}
      </div>
      {error && (
        <div className="toolbar">
          <p className="error" role="alert">
            {error}
          </p>
          <IconButton
            label="Try again"
            icon="refresh"
            // A read, not a change: it shows nothing under way
            onClick={() => {
              load()
            }}
          />
        </div>
      )}
      {cut && (
        <p className="hint" role="status">
          Not all dates of repeating invitations are shown: they take too long
          to work out.
        </p>
      )}
      {view === 'month' ? (
        <div className="month" role="grid" aria-label={title}>
          {WEEKDAYS.map((w) => (
            <div key={w} className="weekday" role="columnheader">
              {w}
            </div>
          ))}
          {range.days.map((d) => {
            const key = dayKey(d)
            const classes = ['day']
            if (d.getMonth() !== anchor.getMonth()) classes.push('other')
            if (key === todayKey) classes.push('today')
            return (
              <div
                key={key}
                className={classes.join(' ')}
                role="gridcell"
                // A click on the day, but not on or beside one of its
                // events, nor on the scrollbar of a crowded day, opens a new
                // event on it; its number is the keyboard's way
                onClick={(e) => {
                  const day = e.currentTarget
                  const x = e.clientX - day.getBoundingClientRect().left
                  if (x >= day.clientLeft + day.clientWidth) return
                  if (!(e.target as Element).closest('button, li, ul'))
                    create(key)
                }}
              >
                <button
                  className="bare day-number"
                  aria-label={`New event on ${dayTitle(d)}`}
                  title="New event"
                  onClick={() => create(key)}
                >
                  <span className="day-number-text">{d.getDate()}</span>
                </button>
                {chips(key)}
              </div>
            )
          })}
        </div>
      ) : (
        <TimeGrid
          view={view}
          label={title}
          days={range.days}
          todayKey={todayKey}
          items={items}
          stale={stale}
          allDayChips={(key) => chips(key, acrossDays)}
          onOpen={open}
          onCreate={create}
          onShowDay={(d) => show('day', d)}
        />
      )}
      {view === 'month' && (
        <div className="agenda" aria-label="Events this month">
          {events !== null && agendaDays.length === 0 && (
            <p className="hint">No events this month.</p>
          )}
          {agendaDays.map((d) => (
            <div key={dayKey(d)} className="agenda-day">
              <h3>{dayTitle(d)}</h3>
              {chips(dayKey(d))}
            </div>
          ))}
        </div>
      )}
      {editing && (
        <EventDialog
          backend={backend}
          address={address}
          fields={editing.fields}
          isNew={editing.isNew}
          rooms={rooms}
          onClose={() => setEditing(null)}
          onSaved={(movedTo) => {
            setChanges((n) => n + 1)
            setEditing(null)
            if (movedTo && !inRange(localDate(movedTo)))
              goTo(localDate(movedTo))
          }}
        />
      )}
      {sharing && (
        <SubscribeDialog
          backend={backend}
          address={address}
          onClose={() => setSharing(false)}
        />
      )}
      {settingRooms && (
        <MeetingRoomsDialog
          backend={backend}
          address={address}
          rooms={rooms}
          error={roomsError}
          reload={loadRooms}
          setOpenchat={setOpenchat}
          onClose={() => setSettingRooms(false)}
        />
      )}
    </section>
  )
}

// The height of an hour in a week or a day, in pixels, and the least an event
// takes there, in minutes, so that a short one can still be clicked
const HOUR_PX = 48
const MIN_MINUTES = 20
// On a touch screen, 44 pixels
const TOUCH_MINUTES = Math.ceil((44 / HOUR_PX) * 60)
// The least height, in pixels, that holds an event's title above its time;
// a shorter event has both on one line
const TWO_LINES_PX = 36
// The hour a week or a day opens at, or with today in it, the hour before now
const FIRST_HOUR = 8
const firstHour = (todayShown: boolean) =>
  todayShown ? Math.max(0, new Date().getHours() - 1) : FIRST_HOUR

// A timed event's part of one day, in minutes from its midnight as the clock
// reads them: a day the clocks change on still has 24 hours here
type Segment = { o: Occurrence; from: number; to: number }
type Placed = Segment & { lane: number; lanes: number }

function segmentOf(o: Occurrence, day: Date): Segment | null {
  const next = dayAfter(day, 1)
  // An event with no length is on the day it starts
  if (o.start >= next || (o.end <= day && o.start < day)) return null
  const minutes = (d: Date) => d.getHours() * 60 + d.getMinutes()
  const from = o.start <= day ? 0 : minutes(o.start)
  const to = o.end >= next ? 24 * 60 : minutes(o.end)
  return { o, from, to: Math.max(to, from) }
}

// Events that overlap share their time's width, each in a lane of its own
function lanesOf(segments: Segment[], least: number): Placed[] {
  const sorted = [...segments].sort((a, b) => a.from - b.from || b.to - a.to)
  const out: Placed[] = []
  let cluster: Placed[] = []
  let laneEnds: number[] = []
  let clusterEnd = -1
  const close = () => {
    for (const p of cluster) p.lanes = laneEnds.length
    cluster = []
    laneEnds = []
    clusterEnd = -1
  }
  for (const s of sorted) {
    const to = Math.max(s.to, s.from + least)
    if (s.from >= clusterEnd) close()
    let lane = laneEnds.findIndex((end) => end <= s.from)
    if (lane < 0) {
      lane = laneEnds.length
      laneEnds.push(to)
    } else {
      laneEnds[lane] = to
    }
    const placed = { ...s, lane, lanes: 1 }
    cluster.push(placed)
    out.push(placed)
    clusterEnd = Math.max(clusterEnd, to)
  }
  close()
  return out
}

// A line at the time now in the day's column while it is today, moved each
// minute
function NowLine({ day }: { day: string }) {
  const [now, setNow] = useState(() => new Date())
  useEffect(() => {
    const timer = window.setInterval(() => setNow(new Date()), 60_000)
    return () => window.clearInterval(timer)
  }, [])
  if (dayKey(now) !== day) return null
  const minutes = now.getHours() * 60 + now.getMinutes()
  return (
    <div
      className="tg-now"
      style={{ top: (minutes / 60) * HOUR_PX }}
      aria-hidden="true"
    />
  )
}

// Short, as "9 AM" or "09", so that they fit a phone's narrow margin
const HOURS = Array.from({ length: 24 }, (_, h) =>
  new Date(2024, 0, 1, h).toLocaleTimeString(undefined, { hour: 'numeric' })
)

// A day's short name and date, at the head of its column
const dayName = (d: Date) => (
  <>
    <span className="tg-weekday">
      {d.toLocaleDateString(undefined, { weekday: 'short' })}
    </span>
    <span className="tg-date">{d.getDate()}</span>
  </>
)

// A week's or a day's events by the hour, with the all-day ones above
function TimeGrid({
  view,
  label,
  days,
  todayKey,
  items,
  stale,
  allDayChips,
  onOpen,
  onCreate,
  onShowDay,
}: {
  view: View
  label: string
  days: Date[]
  todayKey: string
  items: Occurrence[]
  stale: boolean
  allDayChips: (key: string) => ReactNode
  onOpen: (o: Occurrence) => void
  onCreate: (date: string, hour?: number, allDay?: boolean) => void
  onShowDay: (d: Date) => void
}) {
  const scroller = useRef<HTMLDivElement>(null)
  // Opens at the morning, or at the hour now on today, also after a move to
  // another week or day; not at midnight, as today comes into the days shown
  // or they follow it, which would scroll away from where the person is
  const first = dayKey(days[0])
  const todayShown = days.some((d) => dayKey(d) === todayKey)
  const lastToday = useRef(todayKey)
  useLayoutEffect(() => {
    const midnight = lastToday.current !== todayKey
    lastToday.current = todayKey
    if (!midnight && scroller.current)
      scroller.current.scrollTop = firstHour(todayShown) * HOUR_PX
  }, [first, view, todayKey, todayShown])
  // The least an event takes, in minutes
  const least = useCoarse() ? TOUCH_MINUTES : MIN_MINUTES

  const placed = useMemo(() => {
    const timed = items.filter((o) => !acrossDays(o))
    return days.map((d) =>
      lanesOf(
        timed
          .map((o) => segmentOf(o, d))
          .filter((s): s is Segment => s !== null)
          // Drawn at least `least` long, and so earlier at the end of the
          // day, which it would otherwise run past
          .map((s) => ({ ...s, from: Math.min(s.from, 24 * 60 - least) })),
        least
      )
    )
  }, [days, items, least])
  // The grid's sizes, for its style sheet
  const columns = {
    '--days': days.length,
    '--hour': `${HOUR_PX}px`,
  } as CSSProperties

  return (
    <div
      className={`timegrid ${view}`}
      role="group"
      aria-label={label}
      style={columns}
    >
      <div className="tg-scroll" ref={scroller}>
        <div className="tg-head">
          <div className="tg-row">
            <div className="tg-gutter" />
            {days.map((d) => (
              <div
                key={dayKey(d)}
                className={
                  dayKey(d) === todayKey ? 'tg-day-head today' : 'tg-day-head'
                }
              >
                {view === 'day' ? (
                  <span className="tg-day-name">{dayName(d)}</span>
                ) : (
                  <button
                    className="bare tg-day-name"
                    aria-label={`Show ${dayTitle(d)}`}
                    title="Show the day"
                    onClick={() => onShowDay(d)}
                  >
                    {dayName(d)}
                  </button>
                )}
              </div>
            ))}
          </div>
          <div className="tg-row tg-all-day">
            <div className="tg-gutter">All day</div>
            {days.map((d) => (
              <div
                key={dayKey(d)}
                className="tg-cell"
                // An empty part of it opens a new all-day event on the day;
                // the keyboard's way is New event, with All day ticked
                onClick={(e) => {
                  if (!(e.target as Element).closest('button, li, ul'))
                    onCreate(dayKey(d), undefined, true)
                }}
              >
                {allDayChips(dayKey(d))}
              </div>
            ))}
          </div>
        </div>
        <div className="tg-row tg-body">
          <div className="tg-gutter tg-hours" aria-hidden="true">
            {HOURS.map((h, i) => (
              <div key={h} className="tg-hour">
                {i > 0 && h}
              </div>
            ))}
          </div>
          {days.map((d, i) => {
            const key = dayKey(d)
            return (
              <div
                key={key}
                className="tg-column"
                // An empty hour opens a new event there; the toolbar's New
                // event is the keyboard's way
                onClick={(e) => {
                  if (e.target !== e.currentTarget) return
                  const hour = Math.floor(e.nativeEvent.offsetY / HOUR_PX)
                  onCreate(key, Math.min(23, Math.max(0, hour)))
                }}
              >
                {placed[i].map((p, n) => {
                  const height = (Math.max(p.to - p.from, least) / 60) * HOUR_PX
                  const lines = height < TWO_LINES_PX ? ' one-line' : ''
                  const style = {
                    top: (p.from / 60) * HOUR_PX,
                    '--height': `${height}px`,
                    left: `${(p.lane / p.lanes) * 100}%`,
                    width: `${100 / p.lanes}%`,
                  } as CSSProperties
                  return (
                    <button
                      key={`${p.o.fields.uid}/${n}`}
                      className={`${chipClass(p.o.fields)} timed${lines}`}
                      style={style}
                      title={timedTooltip(p.o)}
                      disabled={stale}
                      onClick={() => onOpen(p.o)}
                    >
                      <span className="event-title">
                        {titleText(p.o.fields)}
                      </span>
                      <span className="event-time">{timeText(p.o.start)}</span>
                    </button>
                  )
                })}
                {key === todayKey && <NowLine day={key} />}
              </div>
            )
          })}
        </div>
      </div>
    </div>
  )
}

// A calendar dialog, modal: while it is open nothing else in the webmail can
// be used, so a change it runs ends here. Its Close, and Escape, wait while
// that change runs. The browser does not close it by itself (closedby), and
// if one still does, the calendar takes it as a Close.
function Dialog({
  label,
  title,
  busy,
  onClose,
  children,
}: {
  label: string
  title: string
  busy: boolean
  onClose: () => void
  children: ReactNode
}) {
  // The focus moves into the dialog, and back to where it was when the
  // dialog closes
  const box = useRef<HTMLDialogElement>(null)
  // Escape anywhere in the page, as the focus may be outside the dialog,
  // such as after its button was disabled
  const escape = useRef(() => {})
  escape.current = () => {
    if (!busy) onClose()
  }
  useEffect(() => {
    const keys = (e: KeyboardEvent) => {
      if (e.key !== 'Escape') return
      e.preventDefault()
      escape.current()
    }
    document.addEventListener('keydown', keys)
    return () => document.removeEventListener('keydown', keys)
  }, [])
  // Before it opens, in the order the effects run
  useEffect(() => {
    box.current?.setAttribute('closedby', 'none')
  }, [])
  useModal(box)
  useEffect(() => {
    // The first control, or the dialog itself while its content loads
    const first = box.current?.querySelector<HTMLElement>(
      'input:not(:disabled), select:not(:disabled), textarea:not(:disabled), .compose-body button:not(:disabled)'
    )
    const target = first ?? box.current
    target?.focus()
  }, [])
  return (
    <dialog
      ref={box}
      tabIndex={-1}
      className="dialog event-dialog"
      aria-label={label}
      onCancel={(e) => e.preventDefault()}
      // Closed by the browser after all: the calendar's state follows
      onClose={onClose}
    >
      <div className="compose-bar">
        <h2>{title}</h2>
        <IconButton
          className="bare"
          label="Close"
          icon="close"
          disabled={busy}
          onClick={onClose}
        />
      </div>
      <BusyNote />
      {children}
    </dialog>
  )
}

// A change asked about in a dialog, before it is made: what it asks, what it
// says of the change, and its button, which has the focus
function Confirm({
  question,
  text,
  label,
  icon,
  danger,
  busy,
  onConfirm,
  onCancel,
}: {
  question: string
  text: string
  label: string
  icon: IconName
  danger: boolean
  busy: boolean
  onConfirm: () => void
  onCancel: () => void
}) {
  return (
    <div className="confirm" role="group" aria-label={question}>
      <p>{text}</p>
      <div className="toolbar">
        <IconButton
          variant={danger ? 'danger' : 'primary'}
          label={label}
          icon={icon}
          autoFocus
          disabled={busy}
          onClick={onConfirm}
        />
        <IconButton
          label="Cancel"
          icon="undo"
          disabled={busy}
          onClick={onCancel}
        />
      </div>
    </div>
  )
}

// What a guest's answer shows as
const ANSWERS: Record<Answer, string> = {
  accepted: 'accepted',
  declined: 'declined',
  tentative: 'maybe',
  'needs-action': 'no answer yet',
}

// As the backend has them: at most 50 guests (k_max_guests), and an address
// it takes (valid_address). They are checked here to say so before a save.
const MAX_GUESTS = 50
const ADDRESS = /^[^\s@]+@[^\s@]+\.[^\s@]+$/

const guestCount = (n: number) => `${n} guest${n === 1 ? '' : 's'}`

// The changes of an event's form, each with its button
type EventChange = 'save' | 'delete' | 'accept' | 'decline'

function EventDialog({
  backend,
  address,
  fields: initial,
  isNew,
  rooms,
  onClose,
  onSaved,
}: {
  backend: Mailbox
  address: string // the mailbox's, which invitations come from
  fields: EventFields
  isNew: boolean
  rooms: MeetingRooms | null // null until they load

  onClose: () => void
  // With the start date when a save moved the event, so that its month shows
  onSaved: (movedTo?: string) => void
}) {
  const [f, setF] = useState(initial)
  const [error, setError] = useState('')
  // A change is running, and its button, which shows it
  const [changing, setChanging] = useState<EventChange | null>(null)
  const busy = changing !== null
  const [, track] = useChange()
  // The address being typed into Guests
  const [adding, setAdding] = useState('')
  // The Video meeting chosen, and the link pasted for one
  const choose = () =>
    isNew ? presetChoice(rooms) : choiceOf(initial.meeting?.link ?? null, rooms)
  const [choice, setChoice] = useState<Choice>(choose)
  const [pasted, setPasted] = useState(initial.meeting?.link ?? '')
  // Rooms that load after the form opened set its choice, until one is made
  const picked = useRef(false)
  useEffect(() => {
    if (!picked.current) setChoice(choose())
    // Only the rooms' arrival changes the choice: the form's own fields do not
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [rooms])
  // The meeting as the form has it now: an event the form cannot change
  // keeps its own
  // Until the rooms come, or when they failed to load, a stored meeting stays
  // as it is and a new event has none, unless the member chose one
  const meeting = f.readOnly
    ? f.meeting
    : rooms === null && !picked.current
      ? isNew
        ? null
        : initial.meeting
      : meetingFor(choice, rooms, pasted)
  // A save or delete that tells the guests, while it waits for a yes
  const [asking, setAsking] = useState<'save' | 'delete' | null>(null)
  // What had the focus when the question came, which gets it back after
  const asked = useRef<HTMLElement | null>(null)
  const ask = (what: 'save' | 'delete') => {
    asked.current = document.activeElement as HTMLElement | null
    setAsking(what)
  }
  useEffect(() => {
    if (asking !== null) return
    asked.current?.focus()
    asked.current = null
  }, [asking])
  // This mailbox sends the guests' mail: it organizes the event, or will. An
  // event another organizer wrote shows its guests, and tells them nothing.
  // An invitation is its sender's, with or without an ORGANIZER line
  const ours =
    !initial.invitation &&
    (!initial.organizer || initial.organizer === address.toLowerCase())
  // The guests as stored, and those of them not among `guests`, whom a save
  // tells the event is cancelled
  const stored = initial.guests.map((g) => g.address)
  const takenOff = (guests: Guest[]) =>
    stored.filter((a) => !guests.some((g) => g.address === a))
  const removed = takenOff(f.guests)
  // The guests shown: an invitation's are read-only, without this mailbox,
  // whose own answer the note above them gives
  const listed = f.invitation
    ? f.guests.filter((g) => g.address !== address.toLowerCase())
    : f.guests
  const set = (change: Partial<EventFields>) =>
    setF((now) => ({ ...now, ...change }))
  // An invitation whose organizer an answer can go to
  const answering = f.invitation?.organizer != null

  // Runs a change, then closes; a refusal shows and the form stays
  const run = async (
    change: EventChange,
    work: () => Promise<unknown>,
    movedTo?: string
  ) => {
    setChanging(change)
    let done = false
    await track(
      attempt(async () => {
        await work()
        done = true
      }, setError)
    )
    setChanging(null)
    if (done) onSaved(movedTo)
  }

  // The guests with the typed address too, or null when it cannot be one
  const withTyped = (): Guest[] | null => {
    const typed = adding.trim().toLowerCase()
    if (!typed) return f.guests
    if (!ADDRESS.test(typed)) {
      setError(`${typed} is not an email address.`)
      return null
    }
    if (typed === address.toLowerCase()) {
      setError('This mailbox sends the invitations: it is not a guest.')
      return null
    }
    if (f.guests.some((g) => g.address === typed)) return f.guests
    if (f.guests.length >= MAX_GUESTS) {
      setError(`An event has at most ${MAX_GUESTS} guests.`)
      return null
    }
    return [...f.guests, { address: typed, answer: 'needs-action' }]
  }

  const addGuest = () => {
    const guests = withTyped()
    if (!guests) return
    set({ guests })
    setAdding('')
    setError('')
  }

  // Saves, and tells the guests once they agreed to it
  const save = (told: boolean) => {
    const guests = withTyped()
    if (!guests) return
    if (meeting === undefined) {
      setError(
        choice === 'paste'
          ? 'Paste a meeting link that starts with https://, as the meeting app gives it.'
          : 'The Video meeting picked is gone. Pick another.'
      )
      return
    }
    const next = {
      ...f,
      guests,
      meeting,
      // Kept once set, so that guests taken off can be told
      organizer:
        f.organizer || (ours && guests.length > 0 ? address.toLowerCase() : ''),
    }
    setF(next)
    setAdding('')
    const why = invalidFields(next)
    if (why) {
      setError(why)
      return
    }
    const gone = takenOff(guests)
    const telling = ours && guests.length + gone.length > 0
    if (telling && !told) {
      setError('')
      ask('save')
      return
    }
    setAsking(null)
    run(
      'save',
      async () => {
        await backend.mail_cal_put(
          buildEvent({ ...next, sequence: isNew ? 0 : f.sequence + 1 })
        )
        // Apart, once the event is stored
        if (telling)
          await Promise.all([
            gone.length > 0 && backend.mail_cal_uninvite(f.uid, gone),
            guests.length > 0 &&
              backend.mail_cal_invite(
                f.uid,
                guests.map((g) => g.address)
              ),
          ])
      },
      f.startDate !== initial.startDate ? f.startDate : undefined
    )
  }

  // Deletes, after telling the guests the event is cancelled
  const remove = (told: boolean) => {
    const telling = ours && stored.length > 0
    if (telling && !told) {
      ask('delete')
      return
    }
    setAsking(null)
    run('delete', async () => {
      if (telling) await backend.mail_cal_uninvite(f.uid, stored)
      await backend.mail_cal_delete(f.uid)
    })
  }

  const question =
    asking === 'delete'
      ? `Delete the event, and tell ${guestCount(stored.length)} it is canceled?`
      : f.guests.length > 0
        ? `Send ${isNew ? 'the invitation' : 'the change'} to ${guestCount(f.guests.length)}${removed.length > 0 ? `, and tell ${guestCount(removed.length)} taken off it is canceled` : ''}?`
        : `Tell ${guestCount(removed.length)} taken off it is canceled?`

  const label = isNew ? 'New event' : 'Event'
  return (
    <Dialog
      label={label}
      title={f.title.trim() || label}
      busy={busy}
      onClose={onClose}
    >
      <form
        className="compose-body"
        onSubmit={(e) => {
          e.preventDefault()
          if (!f.readOnly && !asking) save(false)
        }}
      >
        {f.invitation && (
          <p className="hint">
            {invitationText(f)}
            {f.invitation.state === 'unanswered' &&
              ' Accepting it puts it in the calendar’s secret address too.' +
                (answering ? '' : ' The sender is told nothing.')}
            {answering &&
              ` ${f.invitation.state === 'unanswered' ? 'Accept and Decline send' : 'Decline sends'} your answer to ${shown(f.invitation.organizer ?? '')}, from this mailbox; Decline deletes the event. Delete tells no one.`}
            {f.invitation.repeats &&
              ` It repeats: Accept${answering ? ', Decline' : ''} and Delete are for all its dates.`}
          </p>
        )}
        {f.readOnly && !f.invitation && (
          <p className="hint">
            Another calendar app wrote this event in a way this form cannot
            show. It can be deleted here, not changed.
          </p>
        )}
        {/* Held while it saves: a later change would not be in the save */}
        <fieldset
          className="event-fields"
          disabled={f.readOnly || busy || asking !== null}
        >
          <label>
            Title
            <input
              aria-label="Title"
              value={f.title}
              onChange={(e) => set({ title: e.target.value })}
            />
          </label>
          <label className="check">
            <input
              type="checkbox"
              checked={f.allDay}
              onChange={(e) => set({ allDay: e.target.checked })}
            />
            All day
          </label>
          <label>
            Starts
            <span className="when">
              <input
                aria-label="Start date"
                type="date"
                value={f.startDate}
                onChange={(e) => {
                  const startDate = e.target.value
                  // The end moves with the start, keeping the length in days
                  const days =
                    f.startDate && f.endDate
                      ? Math.round(
                          (Date.parse(f.endDate) - Date.parse(f.startDate)) /
                            86_400_000
                        )
                      : 0
                  set({
                    startDate,
                    endDate: startDate ? addDays(startDate, days) : f.endDate,
                  })
                }}
              />
              {!f.allDay && (
                <input
                  aria-label="Start time"
                  type="time"
                  value={f.startTime}
                  onChange={(e) => set({ startTime: e.target.value })}
                />
              )}
            </span>
          </label>
          <label>
            Ends
            <span className="when">
              <input
                aria-label="End date"
                type="date"
                value={f.endDate}
                onChange={(e) => set({ endDate: e.target.value })}
              />
              {!f.allDay && (
                <input
                  aria-label="End time"
                  type="time"
                  value={f.endTime}
                  onChange={(e) => set({ endTime: e.target.value })}
                />
              )}
            </span>
          </label>
          {((ours && !f.readOnly) || listed.length > 0) && (
            <div className="guests">
              {ours && !f.readOnly && (
                <label>
                  Guests
                  <span className="guest-add">
                    <input
                      aria-label="Guest address"
                      type="email"
                      placeholder="name@example.org"
                      value={adding}
                      onChange={(e) => setAdding(e.target.value)}
                      onKeyDown={(e) => {
                        // Enter adds the guest typed; with none, it saves
                        if (e.key !== 'Enter' || !adding.trim()) return
                        e.preventDefault()
                        addGuest()
                      }}
                    />
                    <IconButton
                      label="Add guest"
                      icon="addMember"
                      disabled={!adding.trim()}
                      onClick={addGuest}
                    />
                  </span>
                </label>
              )}
              {listed.length > 0 && (
                <ul className="guest-list" aria-label="Guests">
                  {listed.map((g) => (
                    <li key={g.address}>
                      <span className="guest-address">{g.address}</span>
                      <span className={`guest-answer ${g.answer}`}>
                        {ANSWERS[g.answer]}
                      </span>
                      {ours && (
                        <IconButton
                          className="bare"
                          label={`Remove ${g.address}`}
                          icon="removeMember"
                          onClick={() =>
                            set({
                              guests: f.guests.filter(
                                (other) => other.address !== g.address
                              ),
                            })
                          }
                        />
                      )}
                    </li>
                  ))}
                </ul>
              )}
            </div>
          )}
          {!f.readOnly && (
            <label>
              Video meeting
              <select
                aria-label="Video meeting"
                value={choice}
                onChange={(e) => {
                  picked.current = true
                  setChoice(e.target.value as Choice)
                }}
              >
                {rooms?.openchat && (
                  <option value="direct">Direct chat with me</option>
                )}
                {rooms &&
                  (
                    [
                      ['Everyone’s rooms', rooms.deployment],
                      ['This mailbox’s rooms', rooms.mailbox],
                    ] as const
                  ).map(
                    ([label, list]) =>
                      list.length > 0 && (
                        <optgroup key={label} label={label}>
                          {list.map((r) => (
                            <option key={String(r.id)} value={roomChoice(r)}>
                              {r.name}
                            </option>
                          ))}
                        </optgroup>
                      )
                  )}
                <option value="paste">Paste a link…</option>
                <option value="none">None</option>
              </select>
            </label>
          )}
          {!f.readOnly && choice === 'paste' && (
            <label>
              Meeting link
              <input
                aria-label="Meeting link"
                inputMode="url"
                placeholder="https://…"
                value={pasted}
                onChange={(e) => {
                  // A link typed is a choice: rooms that load after keep it
                  picked.current = true
                  setPasted(e.target.value)
                }}
              />
            </label>
          )}
          <label>
            Where
            <input
              aria-label="Location"
              value={f.location}
              onChange={(e) => set({ location: e.target.value })}
            />
          </label>
          <label>
            Notes
            <textarea
              aria-label="Notes"
              value={f.notes}
              onChange={(e) => set({ notes: e.target.value })}
            />
          </label>
        </fieldset>
        {meeting && (
          <JoinMeeting
            link={meeting.link}
            // The organizer of a direct-chat meeting: its link opens a chat
            // with themselves. Another member's, or one pasted, opens a chat
            // with someone else
            organizing={
              !f.invitation &&
              !!rooms?.openchat &&
              meeting.link === directLink(rooms.openchat)
            }
          />
        )}
        {asking && (
          <Confirm
            question={question}
            text={`${question} They get it by mail from ${address}${asking === 'save' ? ', and their calendars show it; their answers show here' : ''}.`}
            label={asking === 'delete' ? 'Delete and tell' : 'Save and send'}
            icon={asking === 'delete' ? 'trash' : 'send'}
            danger={asking === 'delete'}
            busy={busy}
            onConfirm={() => (asking === 'delete' ? remove(true) : save(true))}
            onCancel={() => setAsking(null)}
          />
        )}
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
        <div className="toolbar">
          {!f.readOnly && (
            <IconButton
              type="submit"
              variant="primary"
              label="Save"
              icon="check"
              busy={changing === 'save'}
              disabled={busy || asking !== null}
            />
          )}
          {f.invitation?.state === 'unanswered' && (
            <IconButton
              variant="primary"
              label="Accept"
              icon="check"
              busy={changing === 'accept'}
              disabled={busy}
              onClick={() =>
                run('accept', () =>
                  answering
                    ? backend.mail_cal_answer(f.uid, true)
                    : backend.mail_cal_accept(f.uid)
                )
              }
            />
          )}
          {answering && (
            <IconButton
              variant="danger"
              label="Decline"
              icon="close"
              busy={changing === 'decline'}
              disabled={busy}
              onClick={() =>
                run('decline', () => backend.mail_cal_answer(f.uid, false))
              }
            />
          )}
          {!isNew && (
            <IconButton
              variant="danger"
              label="Delete"
              icon="trash"
              busy={changing === 'delete'}
              disabled={busy || asking !== null}
              onClick={() => remove(false)}
            />
          )}
        </div>
      </form>
    </Dialog>
  )
}

// The changes to the private link, each confirmed in the dialog first: what
// its button and its confirmation say, and what the confirmation warns of
const LINK_CHANGES = {
  create: {
    label: 'Create link',
    icon: 'link',
    confirm: 'Create the link',
    warning:
      'Anyone who has the link can see every event in this calendar. Give it only to your own calendar apps.',
  },
  replace: {
    label: 'Replace link',
    icon: 'refresh',
    confirm: 'Replace the link',
    warning:
      'Calendar apps that use the current link stop showing this calendar, until they are given the new one.',
  },
  stop: {
    label: 'Turn off link',
    icon: 'close',
    confirm: 'Turn off the link',
    warning:
      'Calendar apps that use the link stop showing this calendar. You can create a new link later.',
  },
} as const
type LinkChange = keyof typeof LINK_CHANGES

// The calendar shown in a calendar app, by a private link to its feed: what
// that means, the link to copy and how to add it, and the link's changes
function SubscribeDialog({
  backend,
  address,
  onClose,
}: {
  backend: Mailbox
  address: string
  onClose: () => void
}) {
  // undefined while it loads, null while there is no link
  const [token, setToken] = useState<string | null | undefined>(undefined)
  const [error, setError] = useState('')
  // A change of the link is running, and its button shows it
  const [changing, setChanging] = useState<LinkChange | null>(null)
  const busy = changing !== null
  const [, track] = useChange()
  // The change asked for, until it is confirmed or cancelled
  const [asking, setAsking] = useState<LinkChange | null>(null)
  // The link last copied: "Copied" shows only while it is the one shown
  const [copied, setCopied] = useState('')
  // Raised after each change, whose confirmation took the focus with it: the
  // focus goes to the link, or to Create link
  const [changed, setChanged] = useState(0)
  const body = useRef<HTMLDivElement>(null)
  useEffect(() => {
    if (changed > 0)
      body.current
        ?.querySelector<HTMLElement>('input, button:not(:disabled)')
        ?.focus()
  }, [changed])

  useEffect(() => {
    let current = true
    backend
      .mail_cal_feed()
      .then((found) => {
        if (current) setToken(found[0] ?? null)
      })
      .catch((e: unknown) => {
        if (current) setError(errorText(e))
      })
    return () => {
      current = false
    }
  }, [backend])

  const run = async (change: LinkChange) => {
    setAsking(null)
    setChanging(change)
    await track(
      attempt(
        async () =>
          setToken(
            change === 'stop'
              ? await backend.mail_cal_feed_stop().then(() => null)
              : await backend.mail_cal_feed_reset()
          ),
        setError
      )
    )
    setChanging(null)
    setChanged((n) => n + 1)
  }

  const { backend: canister, network } = deployment()
  const url = token ? feedUrl(canister, network, token) : ''

  const changeButton = (change: LinkChange, variant?: 'primary' | 'danger') => (
    <IconButton
      variant={variant}
      label={LINK_CHANGES[change].label}
      icon={LINK_CHANGES[change].icon}
      aria-expanded={asking === change}
      busy={changing === change}
      disabled={busy}
      onClick={() => setAsking(asking === change ? null : change)}
    />
  )

  return (
    <Dialog
      label="Show in a calendar app"
      title="Show in a calendar app"
      busy={busy}
      onClose={onClose}
    >
      <div className="compose-body share" ref={body}>
        <p>
          A calendar app on your phone or computer can show the events of{' '}
          {address} by a private link: the events added here and the invitations
          accepted. The app can only read them, and sees no mail.
        </p>
        {token === null && (
          <>
            <p className="hint">There is no link now.</p>
            <div className="toolbar">{changeButton('create', 'primary')}</div>
          </>
        )}
        {token && (
          <>
            <div className="share-link">
              <input
                aria-label="Private link"
                readOnly
                value={url}
                onFocus={(e) => e.target.select()}
              />
              <IconButton
                variant="primary"
                label={copied === url ? 'Copied' : 'Copy link'}
                icon={copied === url ? 'check' : 'copy'}
                disabled={busy}
                onClick={async () => {
                  try {
                    await navigator.clipboard.writeText(url)
                    setCopied(url)
                  } catch {
                    setError('Copy it from the box above.')
                  }
                }}
              />
            </div>
            <ol className="share-steps">
              <li>Copy the link.</li>
              <li>
                In your calendar app, add a calendar &ldquo;from URL&rdquo; or
                &ldquo;by subscribing&rdquo;, and paste the link.
              </li>
              <li>
                The app shows the events, and later changes, each time it
                fetches the link: some apps do so only every few hours.
              </li>
            </ol>
            <h3 className="share-settings">Link settings</h3>
            <div className="toolbar">
              {changeButton('replace')}
              {changeButton('stop', 'danger')}
            </div>
          </>
        )}
        {asking && (
          <Confirm
            question={LINK_CHANGES[asking].confirm}
            text={LINK_CHANGES[asking].warning}
            label={LINK_CHANGES[asking].confirm}
            icon="check"
            danger={asking === 'stop'}
            busy={busy}
            onConfirm={() => {
              // The change's own button shows it: this one is gone
              run(asking)
            }}
            onCancel={() => setAsking(null)}
          />
        )}
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
      </div>
    </Dialog>
  )
}

// An event's video meeting: Join opens its link in a new tab, which gets no
// hold on this page and is not told where it came from
function JoinMeeting({
  link,
  organizing,
}: {
  link: string
  organizing: boolean
}) {
  const host = hostOf(link)
  const chat = host === 'oc.app'
  return (
    <div className="meeting-join">
      <IconButton
        variant="primary"
        label={`Join on ${host}`}
        icon="video"
        onClick={() => window.open(link, '_blank', 'noopener,noreferrer')}
      />
      <p className="hint">
        {organizing
          ? 'A direct chat with you: at meeting time, open your chat with the guest in OpenChat and press Start.'
          : chat
            ? `Opens ${host}. Open the chat, then press Start or Join.`
            : `Opens ${host}.`}
      </p>
    </div>
  )
}

// A preset as the select names it, kind:room. Not chosen, or a room that is
// gone, is None, as presetChoice has it
function presetValue(rooms: MeetingRooms): string {
  const { kind, room } = rooms.preset
  if (kind === 2n) return '2:0'
  if (kind === 3n && roomsOf(rooms).some((r) => r.id === room))
    return `3:${room}`
  return '1:0'
}

// The meeting rooms of a mailbox's events: the member's own OpenChat user id,
// for a direct chat, the mailbox's rooms, which its members share, the room
// its new events start with, and the deployment's rooms, which only an admin
// changes
function MeetingRoomsDialog({
  backend,
  address,
  rooms,
  error: loadError,
  reload,
  setOpenchat,
  onClose,
}: {
  backend: Mailbox
  address: string
  rooms: MeetingRooms | null
  error: string
  reload: () => Promise<void>
  setOpenchat: (id: string) => Promise<void>
  onClose: () => void
}) {
  const [typed, setTyped] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)
  // A room's change in the editor, with the rooms read again after it
  const [editorBusy, setEditorBusy] = useState(false)
  const [error, setError] = useState('')
  const [saved, setSaved] = useState('')
  // The select has no icon for the spinner to replace: its name shows it
  const [choosing, track] = useChange()
  const choosingShown = useSteady(choosing)
  const openchat = typed ?? rooms?.openchat ?? ''

  const run = async (change: () => Promise<unknown>, done: string) => {
    setBusy(true)
    setSaved('')
    let ok = false
    await attempt(async () => {
      await change()
      ok = true
    }, setError)
    if (ok) {
      setError('')
      setSaved(done)
    }
    // Busy until the rooms are read again: the dialog closes on what is stored
    await reload()
    setBusy(false)
  }

  const saveOpenchat = () => {
    const id = openchat.trim() ? openchatIdOf(openchat) : ''
    if (id === null) {
      setError(
        'An OpenChat user id looks like abcde-fghij-klmno-pqrst-cai. In OpenChat, open Profile settings: your User id is under Advanced, with a copy button. Not the longer Hotkey for voting on proposals below it.'
      )
      return
    }
    return run(
      async () => {
        await setOpenchat(id)
        setTyped(null)
      },
      id
        ? 'Your OpenChat user id is saved.'
        : 'Your OpenChat user id is removed.'
    )
  }

  return (
    <Dialog
      label="Meeting rooms"
      title="Meeting rooms"
      busy={busy || editorBusy}
      onClose={onClose}
    >
      <div className="compose-body share">
        <p>
          An event’s Video meeting links to an OpenChat chat, its meeting room.
          The invitation carries the link. At meeting time, someone opens the
          chat and presses Start, and the others press Join. Each guest needs an
          OpenChat account, and to be a member of the chat.
        </p>
        {loadError && (
          <p className="error" role="alert">
            {loadError}
          </p>
        )}
        <h3 className="share-settings">Direct chat with me</h3>
        <ChangeForm className="share-link" onSubmit={saveOpenchat}>
          <input
            aria-label="OpenChat user id"
            placeholder="Your OpenChat user id or profile link"
            value={openchat}
            disabled={rooms === null || busy || editorBusy}
            onChange={(e) => setTyped(e.target.value)}
          />
          <IconButton
            type="submit"
            variant="primary"
            label="Save OpenChat user id"
            icon="check"
            disabled={rooms === null || busy || editorBusy}
          />
        </ChangeForm>
        <p className="hint">
          For meetings of two, in all your mailboxes: the invitation opens the
          guest’s direct chat with you. In OpenChat, open Profile settings: your
          User id is under Advanced, with a copy button.
        </p>
        <h3 className="share-settings">Rooms of {address}</h3>
        <p className="hint">
          Every member of {address} can pick and change them. A room is a
          private group or channel: a public one allows only broadcast calls.
        </p>
        <RoomEditor
          label={`Rooms of ${address}`}
          rooms={rooms && rooms.mailbox}
          failed={loadError !== ''}
          put={(room) => backend.mail_meeting_room_put(room)}
          remove={(id) => backend.mail_meeting_room_delete(id)}
          onChanged={reload}
          onBusy={setEditorBusy}
        />
        <h3 className="share-settings">Everyone’s rooms</h3>
        {rooms === null ? null : rooms.deployment.length > 0 ? (
          <ul className="room-list" aria-label="Everyone’s rooms">
            {rooms.deployment.map((r) => (
              <li key={String(r.id)}>
                <span className="room-name">{r.name}</span>
              </li>
            ))}
          </ul>
        ) : (
          <p className="hint">None.</p>
        )}
        <p className="hint">The admin sets these up, for every mailbox.</p>
        {rooms && (
          <label>
            <span>New events start with {choosingShown && <Spinner />}</span>
            <select
              aria-label="New events start with"
              value={presetValue(rooms)}
              disabled={busy || editorBusy}
              onChange={(e) => {
                const [kind, room] = e.target.value.split(':').map(BigInt)
                track(
                  run(
                    () => backend.mail_meeting_preset_set({ kind, room }),
                    'New events start with that.'
                  )
                )
              }}
            >
              <option value="2:0">Each member’s direct chat</option>
              {roomsOf(rooms).map((r) => (
                <option key={String(r.id)} value={`3:${r.id}`}>
                  {r.name}
                </option>
              ))}
              <option value="1:0">None</option>
            </select>
          </label>
        )}
        {saved && (
          <p className="hint" role="status">
            {saved}
          </p>
        )}
        {error && (
          <p className="error" role="alert">
            {error}
          </p>
        )}
      </div>
    </Dialog>
  )
}
