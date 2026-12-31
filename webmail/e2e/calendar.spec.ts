// The webmail tests of the calendar: events added, changed and deleted, an
// all-day event, events from other apps, invitations by mail, the phone
// width's list, and the private link that calendar apps subscribe to,
// fetched through the local HTTP gateway.
// Each spec file runs on a backend of its own (freshBackend in support.ts).

import { expect, type Locator, type Page, test } from '@playwright/test'
import ICAL from 'ical.js'

import { env } from './local'
import {
  answer,
  asAlice,
  backend,
  deliver,
  DOMAIN,
  drawerItem,
  freshBackend,
  openMail,
  refreshList,
  sentMessage,
  signedIn,
  signedInPhone,
  USER_A,
  waitDrained,
} from './support'

test.describe.configure({ mode: 'serial' })

test.beforeAll(() => freshBackend())

// Each test starts on an empty calendar and makes the events it needs, so
// that it also passes when run on its own
test.beforeEach(async () => {
  const alice = await asAlice()
  const all = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 500n,
  })
  for (const e of all.items) await alice.mail_cal_delete('alice', e.uid)
  // Not shared, also after a test that failed while it was
  await alice.mail_cal_feed_stop('alice')
})

const pad = (n: number) => String(n).padStart(2, '0')
const now = new Date()
// The 3rd of this month
const third = `${now.getFullYear()}-${pad(now.getMonth() + 1)}-03`

async function openCalendar(page: Page): Promise<void> {
  await page.getByRole('button', { name: 'Calendar', exact: true }).click()
  await expect(page.getByRole('region', { name: 'Calendar' })).toBeVisible()
}

// For a page in another time zone, where the month can be the one before or
// after: shows the month that this file's dates are in
async function openThisMonth(page: Page): Promise<void> {
  await openCalendar(page)
  const there = await page.evaluate(() => {
    const d = new Date()
    return d.getFullYear() * 12 + d.getMonth()
  })
  const months = now.getFullYear() * 12 + now.getMonth() - there
  const name = months < 0 ? 'Previous month' : 'Next month'
  for (let i = 0; i < Math.abs(months); i++)
    await page.getByRole('button', { name }).click()
}

const month = (page: Page) => page.locator('.month')
const dialog = (page: Page) => page.locator('.event-dialog')

async function addEvent(
  page: Page,
  title: string,
  fill: (page: Page) => Promise<void> = async () => {}
): Promise<void> {
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill(title)
  await fill(page)
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
}

// Today as a test runs, not as the suite began
function todayText(): string {
  const today = new Date()
  return `${today.getFullYear()}-${pad(today.getMonth() + 1)}-${pad(today.getDate())}`
}

// Fills in a new event's times on the day
const timedOn =
  (day: string) => (start: string, end: string) => async (p: Page) => {
    await dialog(p).getByLabel('Start date').fill(day)
    await dialog(p).getByLabel('Start time').fill(start)
    await dialog(p).getByLabel('End time').fill(end)
  }

// The feed, fetched across origins from a blank page, which has no policy of
// its own: the feed's CORS header lets any page read it
async function fetchFeed(page: Page, url: string) {
  const blank = await page.context().newPage()
  const result = await blank.evaluate(async (address) => {
    try {
      const response = await fetch(address)
      return {
        status: response.status,
        type: response.headers.get('content-type'),
        body: await response.text(),
      }
    } catch {
      // A refusal without CORS headers reads as a network error
      return { status: 0, type: null, body: '' }
    }
  }, url)
  await blank.close()
  return result
}

test('events are added, shown, changed and deleted', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)

  await addEvent(page, 'Tee time', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
    await dialog(p).getByLabel('Start time').fill('09:30')
    await dialog(p).getByLabel('End time').fill('11:00')
    await dialog(p).getByLabel('Location').fill('The club')
    // A soft line break pasted from a word processor is a control character
    await dialog(p).getByLabel('Notes').fill('Bring\u000bclubs')
  })
  const tee = month(page).getByRole('button', { name: /Tee time/ })
  await expect(tee).toHaveCount(1)
  await expect(tee).toContainText('09:30')

  const alice = await asAlice()
  const stored = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 10n,
  })
  expect(stored.items).toHaveLength(1)
  expect(stored.items[0].vevent).toContain('SUMMARY:Tee time')
  expect(stored.items[0].vevent).toContain('LOCATION:The club')
  expect(stored.items[0].vevent).toContain('DESCRIPTION:Bring clubs')
  // One-off, in UTC: no zone to choose, and none stored
  expect(stored.items[0].vevent).toMatch(/^DTSTART:\d{8}T\d{6}Z\r$/m)
  expect(stored.items[0].vevent).not.toContain('TZID')
  expect(stored.items[0].vevent).not.toContain('RRULE')

  // Changed: the same event, with a new title and a higher sequence
  await tee.click()
  await expect(dialog(page).getByLabel('Location')).toHaveValue('The club')
  await expect(dialog(page).getByLabel('Start time')).toHaveValue('09:30')
  await expect(dialog(page).getByLabel('Time zone')).toHaveCount(0)
  await expect(dialog(page).getByLabel('Repeats')).toHaveCount(0)
  await dialog(page).getByLabel('Title').fill('Tee time moved')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(
    month(page).getByRole('button', { name: /Tee time moved/ })
  ).toHaveCount(1)
  const changed = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 10n,
  })
  expect(changed.items).toHaveLength(1)
  expect(changed.items[0].uid).toBe(stored.items[0].uid)
  expect(changed.items[0].vevent).toContain('SEQUENCE:1')

  await month(page)
    .getByRole('button', { name: /Tee time moved/ })
    .click()
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(
    month(page).getByRole('button', { name: /Tee time/ })
  ).toHaveCount(0)
  await context.close()
})

// A timed event on the 3rd, and an all-day event on the 3rd and 4th, added
// through the form
async function addSamples(page: Page): Promise<void> {
  await addEvent(page, 'Round', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
  })
  await addEvent(page, 'Club holiday', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
    await dialog(p).getByLabel('All day').check()
    await dialog(p).getByLabel('End date').fill(third.replace(/03$/, '04'))
  })
}

test('a timed and an all-day event show on their days', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await addSamples(page)
  await expect(month(page).getByRole('button', { name: /Round/ })).toHaveCount(
    1
  )
  const holiday = month(page).locator('.event.all-day', {
    hasText: 'Club holiday',
  })
  await expect(holiday).toHaveCount(2)

  // At phone width, the month's grid has its days' events listed below it
  await page.setViewportSize({ width: 390, height: 844 })
  await expect(month(page)).toBeVisible()
  const agenda = page.getByLabel('Events this month')
  await expect(
    agenda.getByRole('button', { name: /Club holiday/ })
  ).toHaveCount(2)
  await expect(agenda.getByRole('button', { name: /Round/ })).toHaveCount(1)
  await context.close()
})

test('a week and a day show events by the hour, and the view is kept', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const day = todayText()
  const timed = timedOn(day)
  await addEvent(page, 'Standup', timed('10:00', '11:30'))
  await addEvent(page, 'Review', timed('10:30', '11:00'))
  await addEvent(page, 'Holiday', async (p) => {
    await dialog(p).getByLabel('Start date').fill(day)
    await dialog(p).getByLabel('All day').check()
  })

  const view = (name: string) => page.getByRole('button', { name, exact: true })
  await view('Week').click()
  await expect(view('Week')).toHaveAttribute('aria-pressed', 'true')
  await expect(month(page)).toHaveCount(0)
  const grid = page.locator('.timegrid')
  const standup = grid.getByRole('button', { name: /Standup/ })
  // At 10:00, an hour and a half long, at 48 pixels an hour
  await expect(standup).toHaveCSS('top', '480px')
  await expect(standup).toHaveCSS('height', '72px')
  // Overlapping, the two share the day's width side by side
  const review = grid.getByRole('button', { name: /Review/ })
  const [a, b] = [await standup.boundingBox(), await review.boundingBox()]
  expect(b && a && b.x > a.x && Math.abs(a.width - b.width) < 2).toBe(true)
  await expect(
    grid.locator('.tg-all-day').getByRole('button', { name: /Holiday/ })
  ).toHaveCount(1)
  // Next and Previous move by a week
  await page.getByRole('button', { name: 'Next week' }).click()
  await expect(standup).toHaveCount(0)
  await page.getByRole('button', { name: 'Previous week' }).click()
  await expect(standup).toHaveCount(1)
  // An event opens from the grid
  await standup.click()
  await expect(dialog(page).getByLabel('Title')).toHaveValue('Standup')
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // A day of the week opens from its name, and stays after a reload
  await grid.locator('.tg-day-head.today button').click()
  await expect(view('Day')).toHaveAttribute('aria-pressed', 'true')
  await expect(standup).toHaveCount(1)
  await page.reload()
  await openCalendar(page)
  await expect(view('Day')).toHaveAttribute('aria-pressed', 'true')
  await expect(standup).toHaveCount(1)
  // An empty hour opens a new event at that hour
  await page
    .locator('.tg-scroll')
    .evaluate((scroller) => (scroller.scrollTop = 11 * 48))
  await grid
    .locator('.tg-column')
    .click({ position: { x: 4, y: 14 * 48 + 10 } })
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(day)
  await expect(dialog(page).getByLabel('Start time')).toHaveValue('14:00')
  await expect(dialog(page).getByLabel('End time')).toHaveValue('15:00')
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // At phone width a day and a week keep their hours
  await page.setViewportSize({ width: 390, height: 844 })
  await expect(standup).toBeVisible()
  await view('Week').click()
  await expect(grid).toBeVisible()
  await expect(standup).toBeVisible()
  await expect(page.getByLabel('Events this week')).toHaveCount(0)
  await context.close()
})

test("a phone opens on today's hours, with a header that fits and New event floating", async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A, {
    viewport: { width: 390, height: 844 },
  })
  // At phone width the navigation is in the drawer; a reload stays on the
  // calendar, by the address
  await drawerItem(page, 'Calendar')
  const shown = () =>
    expect(page.getByRole('region', { name: 'Calendar' })).toBeVisible()
  await shown()
  const view = (name: string) => page.getByRole('button', { name, exact: true })
  await expect(view('Day')).toHaveAttribute('aria-pressed', 'true')
  const grid = page.locator('.timegrid.day')
  await expect(grid.locator('.tg-day-head.today')).toBeVisible()
  // Scrolled to the hour now, whose line is in sight
  await expect(grid.locator('.tg-now')).toBeInViewport()
  // The title on one line, and the bar no wider than the page
  const title = page.locator('.calendar-bar h2')
  const { height, lineHeight } = await title.evaluate((h) => ({
    height: h.getBoundingClientRect().height,
    lineHeight: parseFloat(getComputedStyle(h).lineHeight),
  }))
  expect(height).toBeLessThan(lineHeight * 1.5)
  const bar = page.locator('.calendar-bar')
  expect(await bar.evaluate((b) => b.scrollWidth <= b.clientWidth)).toBe(true)
  // The tab order is the screen's: the title, Show in a calendar app and
  // Meeting rooms, on the first line, before the moves
  const order = await bar.evaluate((b) =>
    [...b.querySelectorAll('h2, button')].map(
      (e) => e.getAttribute('aria-label') ?? e.tagName
    )
  )
  expect(order.slice(0, 4)).toEqual([
    'H2',
    'Show in a calendar app',
    'Meeting rooms',
    'Previous day',
  ])
  // New event floats at the bottom right, and opens on today
  const add = page.getByRole('button', { name: 'New event', exact: true })
  expect(await add.evaluate((b) => getComputedStyle(b).position)).toBe('fixed')
  // Today as the click sees it, also after midnight since the suite began
  const day = todayText()
  await add.click()
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(day)
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // The phone keeps its own view, and a wider screen its own
  await view('Month').click()
  await page.reload()
  await shown()
  await expect(view('Month')).toHaveAttribute('aria-pressed', 'true')
  await page.setViewportSize({ width: 1280, height: 800 })
  await page.reload()
  await shown()
  await expect(view('Month')).toHaveAttribute('aria-pressed', 'true')
  await view('Week').click()
  await page.setViewportSize({ width: 390, height: 844 })
  await page.reload()
  await shown()
  await expect(view('Month')).toHaveAttribute('aria-pressed', 'true')
  await context.close()
})

test('a click on a day, or on a day of a week, opens New event there', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const ymd = (d: Date) =>
    `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}`
  // Today as the test runs, not as the suite began
  const today = new Date()
  const monday = new Date(
    today.getFullYear(),
    today.getMonth(),
    today.getDate()
  )
  monday.setDate(monday.getDate() - ((monday.getDay() + 6) % 7))
  const wednesday = ymd(
    new Date(monday.getFullYear(), monday.getMonth(), monday.getDate() + 2)
  )
  // An all-day event on this week's Wednesday, whose chip is clicked beside
  await addEvent(page, 'Chip beside', async (p) => {
    await dialog(p).getByLabel('Start date').fill(wednesday)
    await dialog(p).getByLabel('All day').check()
    await dialog(p).getByLabel('End date').fill(wednesday)
  })
  // A click on an event's row, beside its button, opens nothing
  await month(page).locator('li').first().dispatchEvent('click')
  await expect(dialog(page)).toHaveCount(0)
  // A month's day with no event, away from its number
  const date = wednesday.endsWith('-12') ? 13 : 12
  const cell = month(page)
    .getByRole('gridcell')
    .filter({ hasText: new RegExp(`^${date}$`) })
  const box = await cell.first().boundingBox()
  await cell.first().click({ position: { x: 20, y: (box?.height ?? 60) - 10 } })
  const twelfth = ymd(new Date(today.getFullYear(), today.getMonth(), date))
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(twelfth)
  await expect(dialog(page).getByLabel('Start time')).toHaveValue('09:00')
  await expect(dialog(page).getByLabel('All day')).not.toBeChecked()
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // A week's all-day row opens an all-day event on its day
  const view = (name: string) => page.getByRole('button', { name, exact: true })
  await view('Week').click()
  // Beside its event's button, nothing
  await page.locator('.tg-all-day li').first().dispatchEvent('click')
  await expect(dialog(page)).toHaveCount(0)
  // Away from it, a new all-day event on the day
  const wednesdayCell = page.locator('.tg-all-day .tg-cell').nth(2)
  const cellBox = await wednesdayCell.boundingBox()
  await wednesdayCell.click({
    position: { x: 4, y: (cellBox?.height ?? 24) - 1 },
  })
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(wednesday)
  await expect(dialog(page).getByLabel('All day')).toBeChecked()
  await expect(dialog(page).getByLabel('End date')).toHaveValue(wednesday)
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // At phone width too, a day of the month opens New event on it
  await view('Month').click()
  await page.setViewportSize({ width: 390, height: 844 })
  await cell.first().click({ position: { x: 10, y: 40 } })
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(twelfth)
  await context.close()
})

// Whether the part of an event, its title or its time, lies inside its block
// and is tall enough for its 12px text
async function readable(event: Locator, part: string): Promise<boolean> {
  return event.evaluate((block, selector) => {
    const text = block.querySelector(selector)
    if (!text) throw new Error(`no ${selector}`)
    const [outer, inner] = [
      block.getBoundingClientRect(),
      text.getBoundingClientRect(),
    ]
    return (
      inner.height >= 14 &&
      inner.top >= outer.top &&
      inner.bottom <= outer.bottom &&
      inner.right <= outer.right
    )
  }, part)
}

test('a short event shows its title in a week and a day', async ({
  browser,
}) => {
  // Another app's event, at a local time, with a line break in its title
  const day = todayText()
  await putRaw(
    'two-lines',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${day.replaceAll('-', '')}T150000`,
      `DTEND:${day.replaceAll('-', '')}T151500`,
      'SUMMARY:Lunch\\nInvitation from lee@example.org\\, accepted.',
    ],
    new Date(`${day}T15:00`),
    new Date(`${day}T15:15`)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const timed = timedOn(day)
  const long = `Plans ${'for the next quarter '.repeat(12)}`.trim()
  await addEvent(page, 'Sync', timed('10:00', '10:15'))
  await addEvent(page, 'Half', timed('11:00', '11:30'))
  await addEvent(page, 'Most', timed('12:00', '12:45'))
  await addEvent(page, long, timed('13:00', '13:15'))

  const view = (name: string) => page.getByRole('button', { name, exact: true })
  const event = (name: RegExp) =>
    page.locator('.timegrid').getByRole('button', { name })
  for (const name of ['Week', 'Day']) {
    await view(name).click()
    // Its accessible name holds both its title and its time
    for (const short of [/Sync.*10:00/, /Half.*11:00/, /Most.*12:00/]) {
      await expect(event(short)).toHaveCount(1)
      expect(await readable(event(short), '.event-title')).toBe(true)
      expect(await readable(event(short), '.event-time')).toBe(true)
    }
    // A title too long for the block has the line to itself, cut short
    const cut = event(/^Plans/)
    expect(await readable(cut, '.event-title')).toBe(true)
    expect(await readable(cut, '.event-time')).toBe(false)
    expect(
      await cut
        .locator('.event-title')
        .evaluate((title) => title.scrollWidth > title.clientWidth)
    ).toBe(true)
    // The tooltip has all of it
    await expect(cut).toHaveAttribute(
      'title',
      new RegExp(`^${long}\\n.*0?1:00.* – .*0?1:15`)
    )
    // and the title on one line, so that it cannot pass for a line of ours
    await expect(event(/^Lunch/)).toHaveAttribute(
      'title',
      /^Lunch Invitation from lee@example\.org, accepted\.\n[^\n]*$/
    )
  }
  await context.close()
})

test('on a touch screen the days, their names and the events are large enough to tap', async ({
  browser,
}) => {
  const { context, page } = await signedInPhone(browser, USER_A, {
    hasTouch: true,
    isMobile: true,
  })
  await drawerItem(page, 'Calendar')
  const day = todayText()
  const timed = timedOn(day)
  await addEvent(page, 'Tap short', timed('10:00', '10:15'))
  await addEvent(page, 'Tap next', timed('10:15', '10:30'))
  await addEvent(page, 'Tap late', timed('23:40', '23:50'))
  await addEvent(page, 'Tap holiday', async (p) => {
    await dialog(p).getByLabel('Start date').fill(day)
    await dialog(p).getByLabel('All day').check()
  })
  const tall = async (target: Locator, wide = false) => {
    const box = await target.boundingBox()
    if (!box) throw new Error('no target')
    expect(box.height).toBeGreaterThanOrEqual(44)
    if (wide) expect(box.width).toBeGreaterThanOrEqual(44)
  }
  const view = (name: string) => page.getByRole('button', { name, exact: true })
  // A day: its all-day event, and its short events, each drawn 44px tall
  // and so side by side, as they would overlap
  await expect(view('Day')).toHaveAttribute('aria-pressed', 'true')
  const grid = page.locator('.timegrid')
  const short = grid.getByRole('button', { name: /Tap short/ })
  const next = grid.getByRole('button', { name: /Tap next/ })
  await tall(short)
  await tall(next)
  const [a, b] = [await short.boundingBox(), await next.boundingBox()]
  expect(a && b && b.x >= a.x + a.width - 1).toBe(true)
  // A short event at the end of the day is drawn up from its end, inside it
  const late = await grid
    .getByRole('button', { name: /Tap late/ })
    .boundingBox()
  const column = await grid.locator('.tg-column').boundingBox()
  if (!late || !column) throw new Error('no late event or column')
  expect(late.height).toBeGreaterThanOrEqual(44)
  expect(late.y + late.height).toBeLessThanOrEqual(column.y + column.height + 1)
  await tall(
    grid.locator('.tg-all-day').getByRole('button', { name: /Tap holiday/ })
  )
  // A week: the days' names, which show a day
  await view('Week').click()
  await tall(grid.locator('.tg-day-head.today button'), true)
  // On a phone narrower than seven of them, each no wider than its day: at
  // 360 pixels a day is about 42 wide (at 320 the names' own text is wider)
  await page.setViewportSize({ width: 360, height: 640 })
  for (const head of await grid.locator('.tg-day-head').all()) {
    const [cell, name] = [
      await head.boundingBox(),
      await head.locator('button').boundingBox(),
    ]
    if (!cell || !name) throw new Error('no day head')
    expect(name.width).toBeLessThanOrEqual(cell.width + 0.5)
  }
  await page.setViewportSize({ width: 390, height: 844 })
  // A month: the days' numbers, and the events in the grid and below it
  await view('Month').click()
  await tall(month(page).locator('.day.today .day-number'), true)
  // Today marked at the number's size, not the button's
  const mark = await month(page)
    .locator('.day.today .day-number-text')
    .boundingBox()
  expect(mark?.height).toBeLessThan(30)
  // and at 320 pixels the days' numbers fit inside their days
  await page.setViewportSize({ width: 320, height: 640 })
  for (const day of await month(page).locator('.day').all()) {
    const fits = await day.evaluate((d: HTMLElement) => {
      const number = d.querySelector('.day-number') as HTMLElement
      return number.offsetWidth <= d.clientWidth
    })
    expect(fits).toBe(true)
  }
  await page.setViewportSize({ width: 390, height: 844 })
  await tall(month(page).getByRole('button', { name: /Tap holiday/ }))
  await tall(
    page
      .getByLabel('Events this month')
      .getByRole('button', { name: /Tap short/ })
  )
  await context.close()
})

test('a view of today follows it past midnight, and a day shown keeps where it is scrolled', async ({
  browser,
}) => {
  const { context, page } = await signedInPhone(browser, USER_A)
  // The page's clock, which the test moves on to midnight, from now
  await page.clock.install()
  await page.reload()
  await drawerItem(page, 'Calendar')
  const view = (name: string) => page.getByRole('button', { name, exact: true })
  await expect(view('Day')).toHaveAttribute('aria-pressed', 'true')
  const head = page.locator('.timegrid.day .tg-day-head')
  await expect(head).toHaveClass(/today/)
  // Tomorrow, scrolled to the afternoon
  await page.getByRole('button', { name: 'Next day', exact: true }).click()
  await expect(head).not.toHaveClass(/today/)
  const scroller = page.locator('.tg-scroll')
  // 10:00, within what a phone's day can scroll
  const scrolled = await scroller.evaluate((s) => {
    s.scrollTop = 10 * 48
    return s.scrollTop
  })
  expect(scrolled).toBe(10 * 48)
  // The replica refuses calls from a clock this far ahead: the loads after
  // the move fail, which this test does not need
  await page.route(/\/api\/v\d\/canister\//, (route) => route.abort())
  const toMidnight = () =>
    page.evaluate(() => {
      const n = new Date()
      return (
        new Date(n.getFullYear(), n.getMonth(), n.getDate() + 1).getTime() -
        n.getTime()
      )
    })
  const title = page.locator('.calendar-bar h2')
  const shownDay = () =>
    page.evaluate(() =>
      new Date().toLocaleDateString(undefined, {
        weekday: 'long',
        day: 'numeric',
        month: 'long',
        year: 'numeric',
      })
    )
  // Midnight: the day shown is today now, and stays where it was scrolled
  await page.clock.fastForward((await toMidnight()) + 5_000)
  await expect(head).toHaveClass(/today/)
  await expect(title).toHaveText(await shownDay())
  expect(await scroller.evaluate((s) => s.scrollTop)).toBe(scrolled)
  // The next midnight: the view of today moves on to the new day, and still
  // keeps where it was scrolled
  await page.clock.fastForward((await toMidnight()) + 5_000)
  await expect(title).toHaveText(await shownDay())
  await expect(head).toHaveClass(/today/)
  expect(await scroller.evaluate((s) => s.scrollTop)).toBe(scrolled)
  await context.close()
})

test("at midnight a month stays, whose grid only shows today among the month before's days", async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await page.clock.install()
  await page.reload()
  await openCalendar(page)
  const view = (name: string) => page.getByRole('button', { name, exact: true })
  await expect(view('Month')).toHaveAttribute('aria-pressed', 'true')
  // The replica refuses calls from a clock this far ahead
  await page.route(/\/api\/v\d\/canister\//, (route) => route.abort())
  // A month whose grid starts with at least two days of the month before:
  // the clock goes to 10 seconds before the first of them ends
  const { wait, month: next } = await page.evaluate(() => {
    const now = new Date()
    for (let m = 1; ; m++) {
      const first = new Date(now.getFullYear(), now.getMonth() + m, 1)
      const before = (first.getDay() + 6) % 7
      if (before < 2) continue
      const at = new Date(first.getFullYear(), first.getMonth(), 1 - before)
      at.setHours(23, 59, 50)
      // Not one already past, as in a month's last days
      if (at.getTime() <= now.getTime()) continue
      return {
        wait: at.getTime() - now.getTime(),
        month: first.toLocaleDateString(undefined, {
          month: 'long',
          year: 'numeric',
        }),
      }
    }
  })
  // There, the month of today shows, and the next one is chosen
  await page.clock.fastForward(wait)
  await page.getByRole('button', { name: 'Next month', exact: true }).click()
  const title = page.locator('.calendar-bar h2')
  await expect(title).toHaveText(next)
  // At midnight it stays: it is not the month of today
  await page.clock.fastForward(20_000)
  await page.waitForTimeout(500)
  await expect(title).toHaveText(next)
  await context.close()
})

test("a click on a crowded day's scrollbar opens nothing", async ({
  browser,
}) => {
  const today = new Date()
  const twelfth = new Date(today.getFullYear(), today.getMonth(), 12)
  const date = `${twelfth.getFullYear()}${pad(twelfth.getMonth() + 1)}${pad(12)}`
  for (let i = 0; i < 10; i++)
    await putRaw(
      `crowded-${i}`,
      [
        'DTSTAMP:20260101T000000Z',
        `DTSTART;VALUE=DATE:${date}`,
        `SUMMARY:Crowd ${i}`,
      ],
      twelfth,
      new Date(today.getFullYear(), today.getMonth(), 13)
    )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const cell = month(page).locator('.day', {
    has: page.getByRole('button', { name: /Crowd 0/ }),
  })
  await expect(cell.getByRole('button', { name: /Crowd/ })).toHaveCount(10)
  // The strip right of the day's content, where its scrollbar is drawn. The
  // tests' Chrome draws none, so a wide right border stands in for it: a
  // click there reaches the day itself, as one on its scrollbar does
  const strip = await cell.evaluate((d: HTMLElement) => {
    d.style.borderRightWidth = '16px'
    const r = d.getBoundingClientRect()
    return { x: r.left + d.clientLeft + d.clientWidth + 8, y: r.top + 40 }
  })
  await page.mouse.click(strip.x, strip.y)
  await page.waitForTimeout(500)
  await expect(dialog(page)).toHaveCount(0)
  await context.close()
})

test('a calendar app subscribes at the private link', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  // No browser confirmation: each change is confirmed in the dialog
  const asked = answer(page)
  await openCalendar(page)
  await addSamples(page)
  await page.getByRole('button', { name: 'Show in a calendar app' }).click()
  const shown = page.getByRole('dialog', { name: 'Show in a calendar app' })
  await expect(shown).toContainText('The app can only read them')
  await expect(shown).toContainText('There is no link now.')
  // Asked first, and cancelled: still no link
  const make = shown.getByRole('button', { name: 'Create link' })
  await make.click()
  const confirm = shown.getByRole('group', { name: 'Create the link' })
  await expect(confirm).toContainText(
    'Anyone who has the link can see every event in this calendar.'
  )
  await expect(
    confirm.getByRole('button', { name: 'Create the link' })
  ).toBeFocused()
  await confirm.getByRole('button', { name: 'Cancel' }).click()
  await expect(confirm).toBeHidden()
  await expect(make).toBeVisible()
  const alice = await asAlice()
  expect(await alice.mail_cal_feed('alice')).toEqual([])
  await make.click()
  await confirm.getByRole('button', { name: 'Create the link' }).click()
  const address = page.getByLabel('Private link', { exact: true })
  await expect(address).toHaveValue(/\/cal\/[0-9a-f]{32}\.ics$/)
  // The focus is on the link, which took the place of the confirmation
  await expect(address).toBeFocused()
  const url = await address.inputValue()
  const { port } = new URL(env.url)
  expect(url.startsWith(`http://${env.backend}.localhost:${port}/cal/`)).toBe(
    true
  )

  // Through the gateway, as a calendar app reads it
  const feed = await fetchFeed(page, url)
  expect(feed.status).toBe(200)
  expect(feed.type).toBe('text/calendar; charset=utf-8')
  const calendar = new ICAL.Component(ICAL.parse(feed.body))
  expect(calendar.getFirstPropertyValue('x-wr-calname')).toBe(
    'alice@mail.example'
  )
  const titles = calendar
    .getAllSubcomponents('vevent')
    .map((e) => new ICAL.Event(e).summary)
    .sort()
  expect(titles).toEqual(['Club holiday', 'Round'])
  // Times in UTC: the feed needs no zones
  expect(calendar.getAllSubcomponents('vtimezone')).toHaveLength(0)

  await expect(shown).toContainText('add a calendar “from URL”')
  // A new link: the old one stops working
  await shown.getByRole('button', { name: 'Replace link' }).click()
  await expect(
    shown.getByRole('group', { name: 'Replace the link' })
  ).toContainText('stop showing this calendar')
  await shown.getByRole('button', { name: 'Replace the link' }).click()
  await expect(address).not.toHaveValue(url)
  expect((await fetchFeed(page, url)).status).not.toBe(200)
  const renewed = await address.inputValue()
  expect((await fetchFeed(page, renewed)).status).toBe(200)

  await shown.getByRole('button', { name: 'Turn off link' }).click()
  await shown.getByRole('button', { name: 'Turn off the link' }).click()
  await expect(make).toBeVisible()
  await expect(make).toBeFocused()
  expect((await fetchFeed(page, renewed)).status).not.toBe(200)
  expect(asked).toHaveLength(0)
  await context.close()
})

test('the calendar shows no Compose button, the mail does', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  const compose = page.getByRole('button', { name: 'Compose' })
  await expect(compose).toBeVisible()
  await openCalendar(page)
  await expect(
    page.getByRole('button', { name: 'New event', exact: true })
  ).toBeVisible()
  await expect(compose).toHaveCount(0)
  await page.getByRole('button', { name: 'Inbox', exact: true }).click()
  await expect(compose).toBeVisible()
  await context.close()
})

test('a calendar that cannot load leaves the webmail working', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  // As when a new release has replaced the old build's files
  await page.route(/\/Calendar-[^/]*\.js$/, (route) => route.abort())
  await page.getByRole('button', { name: 'Calendar', exact: true }).click()
  await expect(page.getByRole('alert')).toHaveText(
    'The calendar could not load. Reload the webmail to try again.'
  )
  // The calendar's own: the navigation has no Reload
  await expect(
    page
      .locator('.calendar')
      .getByRole('button', { name: 'Reload the webmail' })
  ).toBeVisible()
  await page.getByRole('button', { name: 'Inbox', exact: true }).click()
  await expect(page.getByRole('button', { name: 'Compose' })).toBeVisible()
  await context.close()
})

// A date of this month, or of one some months on, as iCalendar writes it
function ymd(months: number, day: number): string {
  const d = new Date(now.getFullYear(), now.getMonth() + months, day)
  return `${d.getFullYear()}${pad(d.getMonth() + 1)}${pad(d.getDate())}`
}

// The US zones the events below name, with the rules of today: the backend
// takes no TZID without its VTIMEZONE (RFC 5545 3.2.19)
const US_ZONES: Record<string, number> = {
  'America/New_York': -5,
  'America/Chicago': -6,
  'America/Los_Angeles': -8,
}

function zoneBlock(tzid: string): string {
  const hours = US_ZONES[tzid]
  const offset = (h: number) => `-${pad(-h)}00`
  const part = (
    name: string,
    start: string,
    from: number,
    to: number,
    rule: string
  ) => [
    `BEGIN:${name}`,
    `DTSTART:${start}`,
    `TZOFFSETFROM:${offset(from)}`,
    `TZOFFSETTO:${offset(to)}`,
    `RRULE:FREQ=YEARLY;${rule}`,
    `END:${name}`,
  ]
  return [
    'BEGIN:VTIMEZONE',
    `TZID:${tzid}`,
    ...part(
      'DAYLIGHT',
      '19700308T020000',
      hours,
      hours + 1,
      'BYMONTH=3;BYDAY=2SU'
    ),
    ...part(
      'STANDARD',
      '19701101T020000',
      hours + 1,
      hours,
      'BYMONTH=11;BYDAY=1SU'
    ),
    'END:VTIMEZONE',
  ].join('\r\n')
}

// Stores an event as another calendar app would have written it, with the
// zones its lines name
async function putRaw(uid: string, lines: string[], from: Date, to: Date) {
  const named = lines.flatMap((l) => [...l.matchAll(/;TZID="?([^";:]+)/g)])
  const tzids = [...new Set(named.map((m) => m[1]))]
  const alice = await asAlice()
  await alice.mail_cal_put('alice', {
    uid,
    vevent: ['BEGIN:VEVENT', `UID:${uid}`, ...lines, 'END:VEVENT'].join('\r\n'),
    starts: BigInt(Math.floor(from.getTime() / 1000) - 14 * 3600),
    ends: BigInt(Math.floor(to.getTime() / 1000) + 14 * 3600),
    vtimezones: tzids.map((tzid) => ({ tzid, block: zoneBlock(tzid) })),
  })
}

test('an all-day event cannot end before it starts', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Backwards')
  await dialog(page).getByLabel('All day').check()
  await dialog(page).getByLabel('Start date').fill(third.replace(/03$/, '10'))
  await dialog(page).getByLabel('End date').fill(third.replace(/03$/, '09'))
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'The event must end after it starts.'
  )
  await context.close()
})

test('an event longer than two months shows on every day of the grid', async ({
  browser,
}) => {
  await putRaw(
    'season',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART;VALUE=DATE:${ymd(-4, 1)}`,
      `DTEND;VALUE=DATE:${ymd(4, 1)}`,
      'SUMMARY:Season',
    ],
    new Date(now.getFullYear(), now.getMonth() - 4, 1),
    new Date(now.getFullYear(), now.getMonth() + 4, 1)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await expect(
    month(page).locator('.event.all-day', { hasText: 'Season' })
  ).toHaveCount(42)
  const alice = await asAlice()
  await alice.mail_cal_delete('alice', 'season')
  await context.close()
})

test('an event from another app with more than the form writes shows once, read-only', async ({
  browser,
}) => {
  await putRaw(
    'three',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART;TZID="America/New_York":${ymd(0, 5)}T090000`,
      `DTEND;TZID="America/New_York":${ymd(0, 5)}T100000`,
      'RRULE:FREQ=DAILY;COUNT=3',
      `EXDATE;TZID="America/New_York":${ymd(0, 6)}T090000`,
      'SUMMARY:Three days',
      'BEGIN:VALARM',
      'ACTION:DISPLAY',
      'TRIGGER:-PT15M',
      'END:VALARM',
    ],
    new Date(now.getFullYear(), now.getMonth(), 4),
    new Date(now.getFullYear(), now.getMonth(), 9)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  // Its repeat is not expanded: it shows once, on the 5th
  const three = month(page).getByRole('button', { name: /Three days/ })
  await expect(three).toHaveCount(1)
  await three.click()
  await expect(dialog(page)).toContainText('can be deleted here, not changed')
  await expect(dialog(page).getByLabel('Title')).toBeDisabled()
  await expect(dialog(page).getByRole('button', { name: 'Save' })).toHaveCount(
    0
  )
  await dialog(page).getByRole('button', { name: 'Close' }).click()
  // Unchanged: the form never rewrites what it cannot show
  const alice = await asAlice()
  const found = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 100n,
  })
  const saved = found.items.find((e) => e.uid === 'three')?.vevent ?? ''
  expect(saved).toContain('BEGIN:VALARM')
  await alice.mail_cal_delete('alice', 'three')
  await context.close()
})

test('an event the form cannot show is read-only, and can be deleted', async ({
  browser,
}) => {
  await putRaw(
    'hourly',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART;TZID=America/New_York:${ymd(0, 12)}T090000`,
      // Ends in another zone: 09:00 in Chicago is 10:00 in New York
      `DTEND;TZID=America/Chicago:${ymd(0, 12)}T090000`,
      'RRULE:FREQ=HOURLY;COUNT=3',
      'SUMMARY:Hourly',
    ],
    new Date(now.getFullYear(), now.getMonth(), 11),
    new Date(now.getFullYear(), now.getMonth(), 14)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const hourly = month(page).getByRole('button', { name: /Hourly/ })
  await expect(hourly).toHaveCount(1)
  await hourly.click()
  await expect(dialog(page)).toContainText('can be deleted here, not changed')
  await expect(dialog(page).getByLabel('Title')).toBeDisabled()
  await expect(dialog(page).getByRole('button', { name: 'Save' })).toHaveCount(
    0
  )
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(hourly).toHaveCount(0)
  await context.close()
})

test('a dialog takes the focus, and Escape gives it back', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const subscribe = page.getByRole('button', {
    name: 'Show in a calendar app',
  })
  await subscribe.click()
  const shown = page.getByRole('dialog', {
    name: 'Show in a calendar app',
  })
  await expect(shown.getByRole('button', { name: 'Create link' })).toBeVisible()
  await page.keyboard.press('Escape')
  await expect(shown).toBeHidden()
  await expect(subscribe).toBeFocused()

  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(dialog(page).getByLabel('Title')).toBeFocused()
  await page.keyboard.press('Escape')
  await expect(dialog(page)).toBeHidden()
  await context.close()
})

test('the form refuses an event with no length, or before 1970', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('No length')
  await dialog(page).getByLabel('Start time').fill('09:00')
  await dialog(page).getByLabel('End time').fill('09:00')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'The event must end after it starts.'
  )
  await dialog(page).getByLabel('End time').fill('10:00')
  await dialog(page).getByLabel('Start date').fill('1969-12-01')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'The calendar holds events from 1970 on.'
  )
  // The year 75, not 1975
  await dialog(page).getByLabel('Start date').fill('0075-03-01')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'The calendar holds events from 1970 on.'
  )
  await expect(dialog(page).getByLabel('End date')).toHaveValue('0075-03-01')
  // The first day of 1970, all day, wherever the browser is
  await dialog(page).getByLabel('All day').check()
  await dialog(page).getByLabel('Start date').fill('1970-01-01')
  await dialog(page).getByLabel('End date').fill('1970-01-01')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  await context.close()
})

test('a crowded day scrolls, and the phone list has its own rows', async ({
  browser,
}) => {
  await putRaw(
    'phone-row',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 12)}T090000Z`,
      `DTEND:${ymd(0, 12)}T100000Z`,
      'SUMMARY:Phone row',
    ],
    new Date(now.getFullYear(), now.getMonth(), 12),
    new Date(now.getFullYear(), now.getMonth(), 13)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  expect(
    await month(page)
      .locator('.day')
      .first()
      .evaluate((day) => getComputedStyle(day).overflowY)
  ).toBe('auto')
  // The weekday names are one line high, not a week's row
  const names = await month(page).locator('.weekday').first().boundingBox()
  expect(names?.height).toBeLessThan(40)
  await page.setViewportSize({ width: 390, height: 844 })
  const row = page
    .getByLabel('Events this month')
    .getByRole('button', { name: /Phone row/ })
  expect(await row.evaluate((b) => getComputedStyle(b).fontSize)).toBe('14px')
  await context.close()
})

test('an event that cannot be read leaves the others shown', async ({
  browser,
}) => {
  await putRaw(
    'readable',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 13)}T090000Z`,
      `DTEND:${ymd(0, 13)}T100000Z`,
      'SUMMARY:Readable',
    ],
    new Date(now.getFullYear(), now.getMonth(), 13),
    new Date(now.getFullYear(), now.getMonth(), 14)
  )
  await putRaw(
    'bad-end',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 14)}T090000Z`,
      'DTEND:bad',
      'SUMMARY:Bad end',
    ],
    new Date(now.getFullYear(), now.getMonth(), 14),
    new Date(now.getFullYear(), now.getMonth(), 15)
  )
  await putRaw(
    'period',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 15)}T090000Z`,
      `DTEND:${ymd(0, 15)}T100000Z`,
      `RDATE;VALUE=PERIOD:${ymd(0, 16)}T090000Z/${ymd(0, 16)}T100000Z`,
      'SUMMARY:Period',
    ],
    new Date(now.getFullYear(), now.getMonth(), 15),
    new Date(now.getFullYear(), now.getMonth(), 17)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await expect(
    month(page).getByRole('button', { name: /Readable/ })
  ).toHaveCount(1)
  await expect(month(page).getByRole('button', { name: /Period/ })).toHaveCount(
    1
  )
  await expect(
    month(page).getByRole('button', { name: /Bad end/ })
  ).toHaveCount(0)
  const alice = await asAlice()
  for (const uid of ['bad-end', 'period'])
    await alice.mail_cal_delete('alice', uid)
  await context.close()
})

test('an event another app wrote beyond the form opens read-only', async ({
  browser,
}) => {
  const cases: [string, number, string[]][] = [
    // A repeat whose length is a day, kept in local time across a clock
    // change
    [
      'Day long',
      16,
      [
        `DTSTART;TZID=America/New_York:${ymd(0, 16)}T120000`,
        'DURATION:P1D',
        'RRULE:FREQ=DAILY;COUNT=2',
      ],
    ],
    // No zone and no Z: a time read in each viewer's own zone
    [
      'Floating',
      15,
      [`DTSTART:${ymd(0, 15)}T090000`, `DTEND:${ymd(0, 15)}T100000`],
    ],
    [
      'Seconds',
      21,
      [`DTSTART:${ymd(0, 21)}T090030Z`, `DTEND:${ymd(0, 21)}T100030Z`],
    ],
    [
      'Cutoff',
      22,
      [
        `DTSTART:${ymd(0, 22)}T090000Z`,
        `DTEND:${ymd(0, 22)}T100000Z`,
        `RRULE:FREQ=DAILY;UNTIL=${ymd(0, 23)}T080000Z`,
      ],
    ],
    [
      'Weekdays',
      23,
      [
        `DTSTART:${ymd(0, 23)}T090000Z`,
        `DTEND:${ymd(0, 23)}T100000Z`,
        'RRULE:FREQ=WEEKLY;COUNT=2;BYDAY=MO,WE',
      ],
    ],
    // Each property as the form writes it: once, and without parameters
    [
      'Language',
      17,
      [
        `DTSTART:${ymd(0, 17)}T090000Z`,
        `DTEND:${ymd(0, 17)}T100000Z`,
        'DESCRIPTION;LANGUAGE=en:Notes',
      ],
    ],
    [
      'Two notes',
      18,
      [
        `DTSTART:${ymd(0, 18)}T090000Z`,
        `DTEND:${ymd(0, 18)}T100000Z`,
        'DESCRIPTION:One',
        'DESCRIPTION:Two',
      ],
    ],
    // A created date the form could not write back
    [
      'Created day',
      19,
      [
        `DTSTART:${ymd(0, 19)}T090000Z`,
        `DTEND:${ymd(0, 19)}T100000Z`,
        'CREATED;VALUE=DATE:20260101',
      ],
    ],
    // No end: the form would have to make one up
    ['No end', 20, [`DTSTART:${ymd(0, 20)}T090000Z`]],
    [
      'Skip zone',
      24,
      [
        `DTSTART;TZID=America/New_York:${ymd(0, 24)}T090000`,
        `DTEND;TZID=America/New_York:${ymd(0, 24)}T100000`,
        'RRULE:FREQ=DAILY;COUNT=3',
        `EXDATE;TZID=America/Los_Angeles:${ymd(0, 25)}T060000`,
      ],
    ],
    // A meeting other than a video one, which a save would make one
    [
      'Audio',
      26,
      [
        `DTSTART:${ymd(0, 26)}T090000Z`,
        `DTEND:${ymd(0, 26)}T100000Z`,
        'CONFERENCE;VALUE=URI;FEATURE=AUDIO:https://meet.example/a',
      ],
    ],
  ]
  for (const [title, day, lines] of cases) {
    await putRaw(
      title.replace(' ', '-').toLowerCase(),
      ['DTSTAMP:20260101T000000Z', ...lines, `SUMMARY:${title}`],
      new Date(now.getFullYear(), now.getMonth(), day),
      new Date(now.getFullYear(), now.getMonth(), day + 3)
    )
  }
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  for (const [title] of cases) {
    await month(page)
      .getByRole('button', { name: new RegExp(title) })
      .first()
      .click()
    await expect(dialog(page), title).toContainText(
      'can be deleted here, not changed'
    )
    await dialog(page).getByRole('button', { name: 'Close' }).click()
  }
  const alice = await asAlice()
  for (const [title] of cases)
    await alice.mail_cal_delete('alice', title.replace(' ', '-').toLowerCase())
  await context.close()
})

test('an event moved to another month is shown there after the save', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const later = new Date(now.getFullYear(), now.getMonth() + 3, 5)
  const heading = later.toLocaleDateString(undefined, {
    month: 'long',
    year: 'numeric',
  })
  await addEvent(page, 'Moved on', async (p) => {
    await dialog(p)
      .getByLabel('Start date')
      .fill(`${later.getFullYear()}-${pad(later.getMonth() + 1)}-05`)
  })
  await expect(
    page.getByRole('heading', { level: 2, name: heading })
  ).toBeVisible()
  await expect(
    month(page).getByRole('button', { name: /Moved on/ })
  ).toHaveCount(1)
  await context.close()
})

test('the form holds its fields while it saves', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  let release = () => {}
  const gate = new Promise<void>((resolve) => (release = resolve))
  let held = 0
  await page.route(/\/api\/v\d\/canister\/[^/]+\/call$/, async (route) => {
    if (held++ === 0) await gate
    await route.continue()
  })
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Held')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByLabel('Title')).toBeDisabled()
  release()
  await expect(dialog(page)).toBeHidden()
  await expect(month(page).getByRole('button', { name: /Held/ })).toHaveCount(1)
  await context.close()
})

test('a month from before 1970 shows without a load error', async ({
  browser,
}) => {
  await putRaw(
    'early',
    [
      'DTSTAMP:20260101T000000Z',
      'DTSTART:19700115T120000Z',
      'DTEND:19700115T130000Z',
      'SUMMARY:Early',
    ],
    new Date(Date.UTC(1970, 0, 15)),
    new Date(Date.UTC(1970, 0, 16))
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  // Back to January 1970, whose grid starts in December 1969
  const back = (now.getFullYear() - 1970) * 12 + now.getMonth()
  await page
    .getByRole('button', { name: 'Previous month' })
    .evaluate((button: HTMLElement, times: number) => {
      for (let i = 0; i < times; ++i) button.click()
    }, back)
  const january = new Date(1970, 0, 1).toLocaleDateString(undefined, {
    month: 'long',
    year: 'numeric',
  })
  await expect(
    page.getByRole('heading', { level: 2, name: january })
  ).toBeVisible()
  // The month loads: its event shows, and no error
  await expect(month(page).getByRole('button', { name: /Early/ })).toHaveCount(
    1
  )
  await expect(
    page.getByRole('region', { name: 'Calendar' }).getByRole('alert')
  ).toHaveCount(0)
  await context.close()
})

test('Delete in the form deletes only, and never also saves', async ({
  browser,
}) => {
  await putRaw(
    'only-delete',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 9)}T090000Z`,
      `DTEND:${ymd(0, 9)}T100000Z`,
      'SUMMARY:Only delete',
    ],
    new Date(now.getFullYear(), now.getMonth(), 9),
    new Date(now.getFullYear(), now.getMonth(), 10)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Only delete/ })
    .click()
  expect(
    await dialog(page)
      .getByRole('button', { name: 'Delete' })
      .evaluate((b) => (b as HTMLButtonElement).type)
  ).toBe('button')
  // A click in one go, before the page can disable the button
  await dialog(page)
    .getByRole('button', { name: 'Delete' })
    .evaluate((b) => (b as HTMLButtonElement).click())
  await expect(dialog(page)).toBeHidden()
  const alice = await asAlice()
  // A save sent with the delete would bring the event back
  await page.waitForLoadState('networkidle')
  const left = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 10n,
  })
  expect(left.items).toHaveLength(0)
  await context.close()
})

test('a dialog is modal, and stays open while its change runs', async ({
  browser,
}) => {
  await putRaw(
    'waits',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 20)}T090000Z`,
      `DTEND:${ymd(0, 20)}T100000Z`,
      'SUMMARY:Waits',
    ],
    new Date(now.getFullYear(), now.getMonth(), 20),
    new Date(now.getFullYear(), now.getMonth(), 21)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const inbox = await page
    .getByRole('button', { name: 'Inbox', exact: true })
    .boundingBox()
  // The save waits until the test lets it go
  const calls = /\/api\/v\d\/canister\/[^/]+\/call$/
  let release = () => {}
  const gate = new Promise<void>((resolve) => (release = resolve))
  await page.route(calls, async (route) => {
    await gate
    await route.continue()
  })
  await month(page).getByRole('button', { name: /Waits/ }).click()
  await dialog(page).getByLabel('Title').fill('Waited')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  // Nothing leaves the form while it saves: no Close, no Escape, and the
  // rest of the webmail, the navigation too, out of reach behind it
  await expect(
    dialog(page).getByRole('button', { name: 'Close' })
  ).toBeDisabled()
  // Also with the focus outside it, where the browser would close it on a
  // second Escape
  await page.evaluate(() => (document.activeElement as HTMLElement)?.blur())
  await page.keyboard.press('Escape')
  await page.keyboard.press('Escape')
  await expect(dialog(page)).toBeVisible()
  expect(await dialog(page).evaluate((d) => d.matches(':modal'))).toBe(true)
  // A click where the Inbox is reaches only the dialog's backdrop
  expect(inbox).not.toBeNull()
  await page.mouse.click(
    (inbox?.x ?? 0) + (inbox?.width ?? 0) / 2,
    (inbox?.y ?? 0) + (inbox?.height ?? 0) / 2
  )
  await expect(page.getByRole('region', { name: 'Calendar' })).toBeVisible()
  await expect(dialog(page)).toBeVisible()
  // The month's reload after the save waits too: until it is in, the old
  // event shows but does not open, as its form would hold the old fields
  const queries = /\/api\/v\d\/canister\/[^/]+\/query$/
  let reload = () => {}
  const reloaded = new Promise<void>((resolve) => (reload = resolve))
  await page.route(queries, async (route) => {
    if (route.request().postDataBuffer()?.includes('mail_cal_list'))
      await reloaded
    await route.continue()
  })
  release()
  await expect(dialog(page)).toBeHidden()
  await expect(
    month(page).getByRole('button', { name: /Waits/ })
  ).toBeDisabled()
  reload()
  await expect(
    month(page).getByRole('button', { name: /Waited/ })
  ).toBeEnabled()
  await page.unroute(calls)
  await page.unroute(queries)
  await context.close()
})

test('a change that fails shows in its dialog, which stays open', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  // Update calls fail as a lost connection, retries included
  const calls = /\/api\/v\d\/canister\/[^/]+\/call$/
  const failing = () => page.route(calls, (route) => route.abort())

  await failing()
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Never saved')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toBeVisible()
  await expect(dialog(page).getByLabel('Title')).toHaveValue('Never saved')
  await expect(
    dialog(page).getByRole('button', { name: 'Close' })
  ).toBeEnabled()
  await page.unroute(calls)
  await dialog(page).getByRole('button', { name: 'Close' }).click()
  await expect(
    month(page).getByRole('button', { name: /Never saved/ })
  ).toHaveCount(0)

  // A stop that fails leaves the calendar shared, and says so in the dialog
  await page.getByRole('button', { name: 'Show in a calendar app' }).click()
  const shown = page.getByRole('dialog', {
    name: 'Show in a calendar app',
  })
  await shown.getByRole('button', { name: 'Create link' }).click()
  await shown.getByRole('button', { name: 'Create the link' }).click()
  const address = page.getByLabel('Private link', { exact: true })
  await expect(address).toHaveValue(/\.ics$/)
  const kept = await address.inputValue()
  await failing()
  await shown.getByRole('button', { name: 'Turn off link' }).click()
  await shown.getByRole('button', { name: 'Turn off the link' }).click()
  await expect(shown.getByRole('alert')).toBeVisible()
  await expect(address).toHaveValue(kept)
  await page.unroute(calls)
  const alice = await asAlice()
  expect(await alice.mail_cal_feed('alice')).toHaveLength(1)
  await alice.mail_cal_feed_stop('alice')
  await context.close()
})

test('a month that failed to load again can be tried again', async ({
  browser,
}) => {
  await putRaw(
    'retry',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 10)}T090000Z`,
      `DTEND:${ymd(0, 10)}T100000Z`,
      'SUMMARY:Retry',
    ],
    new Date(now.getFullYear(), now.getMonth(), 10),
    new Date(now.getFullYear(), now.getMonth(), 11)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page).getByRole('button', { name: /Retry/ }).click()
  await dialog(page).getByLabel('Title').fill('Retried')
  // The reload after the save fails
  const queries = /\/api\/v\d\/canister\/[^/]+\/query$/
  await page.route(queries, (route) =>
    route.request().postDataBuffer()?.includes('mail_cal_list')
      ? route.abort()
      : route.continue()
  )
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  const calendar = page.getByRole('region', { name: 'Calendar' })
  await expect(calendar.getByRole('alert')).toBeVisible()
  await expect(
    month(page).getByRole('button', { name: /Retry/ })
  ).toBeDisabled()
  await page.unroute(queries)
  await calendar.getByRole('button', { name: 'Try again' }).click()
  await expect(
    month(page).getByRole('button', { name: /Retried/ })
  ).toBeEnabled()
  await expect(calendar.getByRole('alert')).toHaveCount(0)
  await context.close()
})

test('Copied shows only for the address copied, and not during a change', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await context.grantPermissions(['clipboard-read', 'clipboard-write'])
  await openCalendar(page)
  await page.getByRole('button', { name: 'Show in a calendar app' }).click()
  await page.getByRole('button', { name: 'Create link' }).click()
  await page.getByRole('button', { name: 'Create the link' }).click()
  const address = page.getByLabel('Private link', { exact: true })
  await expect(address).toHaveValue(/\.ics$/)
  await page.getByRole('button', { name: 'Copy link' }).click()
  await expect(page.getByRole('button', { name: 'Copied' })).toBeVisible()

  const calls = /\/api\/v\d\/canister\/[^/]+\/call$/
  let release = () => {}
  const gate = new Promise<void>((resolve) => (release = resolve))
  await page.route(calls, async (route) => {
    await gate
    await route.continue()
  })
  const old = await address.inputValue()
  await page.getByRole('button', { name: 'Replace link' }).click()
  await page.getByRole('button', { name: 'Replace the link' }).click()
  await expect(page.getByRole('button', { name: 'Copied' })).toBeDisabled()
  // Nor does the link change again or stop meanwhile
  await expect(
    page.getByRole('button', { name: 'Turn off link' })
  ).toBeDisabled()
  release()
  await expect(address).not.toHaveValue(old)
  // The copy was of the old address
  await expect(page.getByRole('button', { name: 'Copy link' })).toBeEnabled()
  await page.unroute(calls)
  const alice = await asAlice()
  await alice.mail_cal_feed_stop('alice')
  await context.close()
})

test('a calendar opened again shows what changed meanwhile', async ({
  browser,
}) => {
  await putRaw(
    'before',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 10)}T090000Z`,
      `DTEND:${ymd(0, 10)}T100000Z`,
      'SUMMARY:Before',
    ],
    new Date(now.getFullYear(), now.getMonth(), 10),
    new Date(now.getFullYear(), now.getMonth(), 11)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'Inbox', exact: true }).click()
  // Another member adds an event meanwhile
  await putRaw(
    'meanwhile',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 11)}T090000Z`,
      `DTEND:${ymd(0, 11)}T100000Z`,
      'SUMMARY:Meanwhile',
    ],
    new Date(now.getFullYear(), now.getMonth(), 11),
    new Date(now.getFullYear(), now.getMonth(), 12)
  )
  await openCalendar(page)
  await expect(
    month(page).getByRole('button', { name: /Meanwhile/ })
  ).toHaveCount(1)
  await expect(
    month(page).getByRole('button', { name: /Before/ })
  ).toBeEnabled()
  await context.close()
})

test("the bar's Refresh shows what changed meanwhile, without leaving the calendar", async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await expect(month(page)).toBeVisible()
  // Another member adds an event meanwhile
  await putRaw(
    'refreshed',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 9)}T090000Z`,
      `DTEND:${ymd(0, 9)}T100000Z`,
      'SUMMARY:Refreshed',
    ],
    new Date(now.getFullYear(), now.getMonth(), 9),
    new Date(now.getFullYear(), now.getMonth(), 10)
  )
  await refreshList(page)
  await expect(
    month(page).getByRole('button', { name: /Refreshed/ })
  ).toHaveCount(1)
  await context.close()
})

test('the address is offered only to copy', async ({ browser }) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'Show in a calendar app' }).click()
  await page.getByRole('button', { name: 'Create link' }).click()
  await page.getByRole('button', { name: 'Create the link' }).click()
  // The feed's own address: https on the IC, http on this local network
  await expect(page.getByLabel('Private link', { exact: true })).toHaveValue(
    new RegExp(`^http://${env.backend}\\.localhost(:\\d+)?/cal/[^/]+\\.ics$`)
  )
  // No webcal link: many apps fetch one over plain http, which would show
  // the token to the network
  await expect(page.locator('a[href^="webcal"]')).toHaveCount(0)
  await expect(
    page.getByRole('button', { name: 'Open in a calendar app' })
  ).toHaveCount(0)
  await expect(page.getByText('Copy the link.')).toBeVisible()
  await expect(page.getByText('open it in one')).toHaveCount(0)
  await expect(page.getByRole('button', { name: 'Copy link' })).toBeEnabled()
  await context.close()
})

test('Escape closes a dialog whose focus is outside it, and another opens', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await page.evaluate(() => (document.activeElement as HTMLElement)?.blur())
  await page.keyboard.press('Escape')
  await expect(dialog(page)).toHaveCount(0)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(dialog(page)).toBeVisible()
  await expect(dialog(page).getByLabel('Title')).toBeFocused()
  await context.close()
})

test('an event in the hour the clocks go back keeps its time when saved', async ({
  browser,
}) => {
  // In New York the clocks go back on the first Sunday of November, from
  // 06:00 UTC: 06:30 UTC shows as 01:30, which also names 05:30 UTC
  const year = now.getMonth() === 11 ? now.getFullYear() + 1 : now.getFullYear()
  const first = new Date(Date.UTC(year, 10, 1))
  const sunday = 1 + ((7 - first.getUTCDay()) % 7)
  const day = `${year}11${String(sunday).padStart(2, '0')}`
  await putRaw(
    'fall-back',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${day}T063000Z`,
      `DTEND:${day}T073000Z`,
      'SUMMARY:Fall back',
    ],
    new Date(Date.UTC(year, 10, sunday, 6, 30)),
    new Date(Date.UTC(year, 10, sunday, 7, 30))
  )
  const { context, page } = await signedIn(browser, USER_A, {
    timezoneId: 'America/New_York',
  })
  await openThisMonth(page)
  const months = (year - now.getFullYear()) * 12 + 10 - now.getMonth()
  for (let i = 0; i < months; i++)
    await page.getByRole('button', { name: 'Next month' }).click()
  for (let i = 0; i > months; i--)
    await page.getByRole('button', { name: 'Previous month' }).click()
  await month(page)
    .getByRole('button', { name: /Fall back/ })
    .click()
  await expect(dialog(page).getByLabel('Start time')).toHaveValue('01:30')
  await dialog(page).getByLabel('Title').fill('Fall back renamed')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  const alice = await asAlice()
  const found = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 100n,
  })
  const saved = found.items.find((e) => e.uid === 'fall-back')?.vevent ?? ''
  expect(saved).toContain('SUMMARY:Fall back renamed')
  expect(saved).toContain(`DTSTART:${day}T063000Z`)
  expect(saved).toContain(`DTEND:${day}T073000Z`)
  await context.close()
})

test('a time the clocks skip is refused, not saved as another', async ({
  browser,
}) => {
  // In New York the clocks go forward on the second Sunday of March, from
  // 02:00 to 03:00
  const year = now.getFullYear() + 1
  const first = new Date(Date.UTC(year, 2, 1))
  const sunday = 8 + ((7 - first.getUTCDay()) % 7)
  const date = `${year}-03-${String(sunday).padStart(2, '0')}`
  const { context, page } = await signedIn(browser, USER_A, {
    timezoneId: 'America/New_York',
  })
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Skipped')
  await dialog(page).getByLabel('Start date').fill(date)
  await dialog(page).getByLabel('End date').fill(date)
  await dialog(page).getByLabel('Start time').fill('02:30')
  await dialog(page).getByLabel('End time').fill('04:00')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'That time does not exist on that day here: the clocks skip it.'
  )
  // An hour later is fine
  await dialog(page).getByLabel('Start time').fill('03:30')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  await context.close()
})

// Delivers an invitation to an event on the 12th, 16:00 to 17:00 in New York,
// as a calendar service sends it
async function invite(
  uid: string,
  title: string,
  {
    method = 'REQUEST',
    sequence = 0,
    extra = [] as string[],
    organizer = 'ORGANIZER:mailto:sender@sender.example',
  } = {}
): Promise<void> {
  const ics = [
    'BEGIN:VCALENDAR',
    'VERSION:2.0',
    `METHOD:${method}`,
    zoneBlock('America/New_York'),
    'BEGIN:VEVENT',
    `UID:${uid}`,
    'DTSTAMP:20261202T152400Z',
    ...(organizer ? [organizer] : []),
    `SEQUENCE:${sequence}`,
    `DTSTART;TZID=America/New_York:${ymd(0, 12)}T160000`,
    `DTEND;TZID=America/New_York:${ymd(0, 12)}T170000`,
    `SUMMARY:${title}`,
    'LOCATION:Room 1',
    ...extra,
    'END:VEVENT',
    'END:VCALENDAR',
    '',
  ].join('\r\n')
  deliver({
    subject: `Invitation: ${title}`,
    contentType: 'multipart/alternative; boundary="alt"',
    body: [
      '--alt',
      'Content-Type: text/html; charset=utf-8',
      '',
      '<p>You are invited</p>',
      '--alt',
      `Content-Type: text/calendar; charset=utf-8; method=${method}`,
      '',
      ics,
      '--alt--',
      '',
    ].join('\r\n'),
  })
  await waitDrained()
}

test('an invitation by mail shows, is accepted, and follows its sender', async ({
  browser,
}) => {
  await invite('e2e-party', 'Party')
  // In a browser elsewhere, at its own local time
  const { context, page } = await signedIn(browser, USER_A, {
    timezoneId: 'Asia/Kolkata',
  })
  await openThisMonth(page)
  const party = month(page).getByRole('button', { name: /Party/ })
  await expect(party).toHaveCount(1)
  await expect(party).toHaveClass(/unanswered/)
  await party.click()
  await expect(dialog(page)).toContainText(
    'Invitation from sender@sender.example, not answered.'
  )
  await expect(dialog(page).getByLabel('Location')).toHaveValue('Room 1')
  await expect(dialog(page).getByLabel('Title')).toBeDisabled()
  // The zone its sender sent: 16:00 in New York is 01:30 or 02:30 the next
  // day, as the clocks there are
  await expect(dialog(page).getByLabel('Start time')).toHaveValue(/^0[12]:30$/)
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(
    third.replace(/03$/, '13')
  )
  await expect(dialog(page).getByRole('button', { name: 'Save' })).toHaveCount(
    0
  )
  await expect(dialog(page)).toContainText(
    'Accept and Decline send your answer to sender@sender.example'
  )
  await dialog(page).getByRole('button', { name: 'Accept' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(party).not.toHaveClass(/unanswered/)
  // Its organizer is told, from the mailbox
  const sent = await sentMessage('Accepted: Party')
  expect(sent?.summary.to).toEqual(['sender@sender.example'])
  expect(
    sent?.attachments.map((a) =>
      Buffer.from(a.content as Uint8Array).toString()
    )
  ).toEqual([
    expect.stringContaining('ATTENDEE;PARTSTAT=ACCEPTED:mailto:alice@'),
  ])

  // Cancelled, it leaves the calendar, while another invitation of the same
  // day shows
  await invite('e2e-party', 'Party', { method: 'CANCEL', sequence: 1 })
  await invite('e2e-picnic', 'Picnic')
  await page.reload()
  await openThisMonth(page)
  await expect(month(page).getByRole('button', { name: /Picnic/ })).toHaveCount(
    1
  )
  await expect(party).toHaveCount(0)
  await context.close()
})

test('declining an invitation tells its organizer and deletes it', async ({
  browser,
}) => {
  await invite('e2e-dinner', 'Dinner')
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const dinner = month(page).getByRole('button', { name: /Dinner/ })
  await dinner.click()
  await dialog(page).getByRole('button', { name: 'Decline' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(dinner).toHaveCount(0)
  const sent = await sentMessage('Declined: Dinner')
  expect(sent?.summary.to).toEqual(['sender@sender.example'])
  await context.close()
})

// A guest's answer by mail, as their calendar service sends it
async function replyFrom(guest: string, uid: string, partstat: string) {
  const [user, domain] = guest.split('@')
  const ics = [
    'BEGIN:VCALENDAR',
    'VERSION:2.0',
    'METHOD:REPLY',
    'BEGIN:VEVENT',
    `UID:${uid}`,
    'DTSTAMP:20261203T120000Z',
    `ATTENDEE;PARTSTAT=${partstat}:mailto:${guest}`,
    'END:VEVENT',
    'END:VCALENDAR',
    '',
  ].join('\r\n')
  deliver({
    subject: `Answer from ${guest}`,
    from: guest,
    envelopeUser: user,
    envelopeDomain: domain,
    contentType: 'multipart/alternative; boundary="alt"',
    body: [
      '--alt',
      'Content-Type: text/plain; charset=utf-8',
      '',
      'An answer',
      '--alt',
      'Content-Type: text/calendar; charset=utf-8; method=REPLY',
      '',
      ics,
      '--alt--',
      '',
    ].join('\r\n'),
  })
  await waitDrained()
}

// The calendars sent to whom, by subject, newest first
async function sentTo(subject: string) {
  const alice = await asAlice()
  const { items } = await alice.mail_outbox_list('alice', {
    cursor: [],
    limit: 50n,
  })
  return items.filter((m) => m.subject === subject).map((m) => m.to)
}

test('guests are invited, told of changes, and their answers show', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Board games')
  const guest = dialog(page).getByLabel('Guest address')
  // Enter adds the address typed, as does the button
  await guest.fill('Friend@Example.org')
  await guest.press('Enter')
  await guest.fill('not an address')
  await dialog(page).getByRole('button', { name: 'Add guest' }).click()
  await expect(dialog(page).getByRole('alert')).toContainText(
    'not an email address'
  )
  await guest.fill('pal@example.org')
  await dialog(page).getByRole('button', { name: 'Add guest' }).click()
  const guests = dialog(page).getByRole('list', { name: 'Guests' })
  await expect(guests.getByRole('listitem')).toHaveText([
    /friend@example\.org\s*no answer yet/,
    /pal@example\.org\s*no answer yet/,
  ])
  // Saving asks first, in the dialog
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  const ask = dialog(page).getByRole('group', {
    name: 'Send the invitation to 2 guests?',
  })
  await expect(ask).toBeVisible()
  await expect(ask.getByRole('button', { name: 'Save and send' })).toBeFocused()
  // Cancel gives the focus back to Save, and asks again
  await ask.getByRole('button', { name: 'Cancel' }).click()
  await expect(ask).toBeHidden()
  await expect(
    dialog(page).getByRole('button', { name: 'Save', exact: true })
  ).toBeFocused()
  await dialog(page).getByRole('button', { name: 'Save', exact: true }).click()
  await ask.getByRole('button', { name: 'Save and send' }).click()
  await expect(dialog(page)).toBeHidden()
  const sent = await sentMessage('Invitation: Board games')
  expect(sent?.summary.to).toEqual(['friend@example.org', 'pal@example.org'])
  const [invite] =
    sent?.attachments.map((a) =>
      Buffer.from(a.content as Uint8Array)
        .toString()
        .replace(/\r\n /g, '')
    ) ?? []
  expect(invite).toContain('METHOD:REQUEST')
  expect(invite).toMatch(/ORGANIZER:mailto:alice@/)
  expect(invite).toContain(
    'ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:friend@example.org'
  )

  // A guest's answer by mail shows
  const alice = await asAlice()
  const [{ uid }] = (
    await alice.mail_cal_list('alice', {
      from: 0n,
      to: 253_402_300_799n,
      cursor: [],
      limit: 9n,
    })
  ).items
  await replyFrom('friend@example.org', uid, 'ACCEPTED')
  await page.reload()
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Board games/ })
    .click()
  await expect(guests.getByRole('listitem')).toHaveText([
    /friend@example\.org\s*accepted/,
    /pal@example\.org\s*no answer yet/,
  ])

  // A guest taken off is told it is canceled; the others get the change
  await dialog(page)
    .getByRole('button', { name: 'Remove pal@example.org' })
    .click()
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await dialog(page)
    .getByRole('group', {
      name: 'Send the change to 1 guest, and tell 1 guest taken off it is canceled?',
    })
    .getByRole('button', { name: 'Save and send' })
    .click()
  await expect(dialog(page)).toBeHidden()
  expect(await sentTo('Canceled: Board games')).toEqual([['pal@example.org']])
  // Newest first
  expect(await sentTo('Invitation: Board games')).toEqual([
    ['friend@example.org'],
    ['friend@example.org', 'pal@example.org'],
  ])

  // Deleting it tells the guests too, once asked
  await month(page)
    .getByRole('button', { name: /Board games/ })
    .click()
  await expect(guests.getByRole('listitem')).toHaveText([
    /friend@example\.org\s*accepted/,
  ])
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await dialog(page)
    .getByRole('group', {
      name: 'Delete the event, and tell 1 guest it is canceled?',
    })
    .getByRole('button', { name: 'Delete and tell' })
    .click()
  await expect(dialog(page)).toBeHidden()
  await expect(
    month(page).getByRole('button', { name: /Board games/ })
  ).toHaveCount(0)
  expect(await sentTo('Canceled: Board games')).toContainEqual([
    'friend@example.org',
  ])
  await context.close()
})

test('an event another organizer wrote shows its guests and tells them nothing', async ({
  browser,
}) => {
  const day = new Date(now.getFullYear(), now.getMonth(), 3)
  await putRaw(
    'organized-elsewhere',
    [
      'DTSTAMP:20260101T000000Z',
      `DTSTART:${ymd(0, 3)}T100000Z`,
      `DTEND:${ymd(0, 3)}T110000Z`,
      'SUMMARY:Their meeting',
      'ORGANIZER:mailto:boss@corp.example',
      'ATTENDEE;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:friend@example.org',
    ],
    day,
    new Date(day.getTime() + 86_400_000)
  )
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Their meeting/ })
    .click()
  await expect(
    dialog(page).getByRole('list', { name: 'Guests' }).getByRole('listitem')
  ).toHaveText([/friend@example\.org\s*accepted/])
  await expect(dialog(page).getByLabel('Guest address')).toHaveCount(0)
  await expect(
    dialog(page).getByRole('button', { name: /^Remove / })
  ).toHaveCount(0)
  // Deleted without a question, and without mail
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(
    month(page).getByRole('button', { name: /Their meeting/ })
  ).toHaveCount(0)
  expect(await sentTo('Canceled: Their meeting')).toEqual([])
  await context.close()
})

test('a received invitation shows its other guests read-only', async ({
  browser,
}) => {
  await invite('e2e-guests', 'Guarded tern', {
    extra: [
      `ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:alice@${DOMAIN}`,
      'ATTENDEE;PARTSTAT=ACCEPTED:mailto:Friend@Example.org',
      'ATTENDEE;PARTSTAT=DECLINED:mailto:pal@example.org',
    ],
  })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Guarded tern/ })
    .click()
  // The others with their answers; this mailbox's own is the note's
  await expect(
    dialog(page).getByRole('list', { name: 'Guests' }).getByRole('listitem')
  ).toHaveText([
    /^friend@example\.org\s*accepted$/,
    /^pal@example\.org\s*declined$/,
  ])
  await expect(dialog(page).getByLabel('Guest address')).toHaveCount(0)
  await expect(
    dialog(page).getByRole('button', { name: /^Remove / })
  ).toHaveCount(0)
  await context.close()
})

test('the note shows marks in the organizer address as U+FFFD', async ({
  browser,
}) => {
  // A right-to-left override, with which the address would read reversed
  await invite('e2e-bidi', 'Mirror', {
    organizer: 'ORGANIZER:mailto:evil\u202Emoc.knab@sender.example',
  })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Mirror/ })
    .click()
  await expect(dialog(page)).toContainText(
    'your answer to evil\uFFFDmoc.knab@sender.example, from'
  )
  await expect(dialog(page)).not.toContainText('\u202E')
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(dialog(page)).toBeHidden()
  await context.close()
})

test('an invitation without an organizer is deleted and tells no one', async ({
  browser,
}) => {
  await invite('e2e-no-organizer', 'Picnic', {
    organizer: '',
    extra: ['ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:friend@example.org'],
  })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Picnic/ })
    .click()
  await expect(dialog(page).getByLabel('Guest address')).toHaveCount(0)
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(dialog(page)).toBeHidden()
  await expect(month(page).getByRole('button', { name: /Picnic/ })).toHaveCount(
    0
  )
  expect(await sentTo('Canceled: Picnic')).toEqual([])
  await context.close()
})

test('a message adds its invitation to the calendar again', async ({
  browser,
}) => {
  await invite('e2e-lunch', 'Guillemot lunch')
  const alice = await asAlice()
  const window = { from: 0n, to: 253_402_300_799n, cursor: [] as [], limit: 9n }
  const [{ uid }] = (await alice.mail_cal_list('alice', window)).items
  await alice.mail_cal_delete('alice', uid)
  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'guillemot')
  const add = page.getByRole('button', { name: 'Add to calendar' })
  await add.click()
  await expect(page.locator('.invited')).toContainText(
    'Added to the calendar, not accepted yet.'
  )
  expect((await alice.mail_cal_list('alice', window)).items).toHaveLength(1)
  await add.click()
  await expect(page.locator('.invited')).toContainText(
    'The calendar has this invitation, or a later one.'
  )
  await context.close()
})

test('an invitation that repeats shows on each of its dates', async ({
  browser,
}) => {
  await invite('e2e-weekly', 'Weekly', {
    extra: [
      'RRULE:FREQ=DAILY;COUNT=4',
      `EXDATE;TZID=America/New_York:${ymd(0, 13)}T160000`,
    ],
  })
  const { context, page } = await signedIn(browser, USER_A, {
    timezoneId: 'America/New_York',
  })
  await openThisMonth(page)
  // Four dates, without the second
  const weekly = month(page).getByRole('button', { name: /Weekly/ })
  await expect(weekly).toHaveCount(3)
  await weekly.nth(1).click()
  await expect(dialog(page).getByLabel('Start date')).toHaveValue(
    third.replace(/03$/, '14')
  )
  await expect(dialog(page).getByLabel('Start time')).toHaveValue('16:00')
  await expect(dialog(page)).toContainText('for all its dates')
  await dialog(page).getByRole('button', { name: 'Delete' }).click()
  await expect(weekly).toHaveCount(0)
  await context.close()
})

// Video meetings: rooms of the deployment, set up by the controller, and of
// the mailbox, set up by alice, and her own OpenChat user id. Each test
// starts with none of them.
const TEAM = 'https://oc.app/community/dgegb-daaaa-aaaar-arlhq-cai/channel/7'
// As OpenChat's Copy url gives a group's link
const TOWER = 'https://oc.app/chats/group/ryjl3-tyaaa-aaaaa-aaaba-cai'
const OPENCHAT_USER = '3skqk-iqaaa-aaaaf-aaa3q-cai'

async function noRooms(): Promise<void> {
  const alice = await asAlice()
  const rooms = await alice.mail_meeting_rooms('alice')
  for (const r of rooms.mailbox)
    await alice.mail_meeting_room_delete('alice', r.id)
  for (const r of rooms.deployment)
    backend('admin_meeting_room_delete', `(${r.id} : nat64)`)
  await alice.mail_meeting_preset_set('alice', { kind: 0n, room: 0n })
  await alice.mail_openchat_set('')
}

// The id an admin's put replied, such as (7 : nat64)
function adminRoom(name: string, link: string): bigint {
  const reply = backend(
    'admin_meeting_room_put',
    `(record { id = 0 : nat64; name = "${name}"; link = "${link}" })`
  )
  return BigInt(/\((\d[\d_]*) : nat64\)/.exec(reply)![1].replace(/_/g, ''))
}

// The one stored event's block, its folded lines joined
async function storedEvent(): Promise<string> {
  const alice = await asAlice()
  const { items } = await alice.mail_cal_list('alice', {
    from: 0n,
    to: 253_402_300_799n,
    cursor: [],
    limit: 10n,
  })
  expect(items).toHaveLength(1)
  return items[0].vevent.replace(/\r\n /g, '')
}

// Where Join takes the page: a stand-in for OpenChat and other hosts, which
// says whether it can reach the calendar's page, and what it was told of it
async function joined(page: Page, join: Locator) {
  const context = page.context()
  await context.route(/^https:\/\/(oc\.app|meet\.example)\//, (route) =>
    route.fulfill({ contentType: 'text/html', body: '<p>Meeting</p>' })
  )
  const [opened] = await Promise.all([
    context.waitForEvent('page'),
    join.click(),
  ])
  await opened.waitForLoadState()
  const result = {
    url: opened.url(),
    opener: await opened.evaluate(() => window.opener !== null),
    referrer: await opened.evaluate(() => document.referrer),
  }
  await opened.close()
  return result
}

const meetingPicker = (page: Page) => dialog(page).getByLabel('Video meeting')

test('a video meeting room goes into the event, and Join opens it alone', async ({
  browser,
}) => {
  await noRooms()
  const team = adminRoom('Team channel', TEAM)
  const alice = await asAlice()
  const tower = await alice.mail_meeting_room_put('alice', {
    id: 0n,
    name: 'ATT TowerChain',
    link: TOWER,
  })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)

  // A mailbox that chose nothing starts new events with no meeting, also
  // when everyone has a room; the rooms are offered
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(
    meetingPicker(page).locator('option', { hasText: 'ATT TowerChain' })
  ).toHaveCount(1)
  await expect(
    meetingPicker(page).locator(`option[value="room:${team}"]`)
  ).toHaveCount(1)
  await expect(meetingPicker(page)).toHaveValue('none')
  await meetingPicker(page).selectOption(`room:${team}`)
  // Without an OpenChat user id there is no direct chat to offer
  await expect(
    meetingPicker(page).locator('option[value="direct"]')
  ).toHaveCount(0)
  await dialog(page).getByLabel('Title').fill('Stand-up')
  await dialog(page).getByLabel('Start date').fill(third)
  await dialog(page).getByLabel('Notes').fill('Agenda')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  let vevent = await storedEvent()
  expect(vevent).toContain(
    `CONFERENCE;FEATURE=VIDEO;LABEL=Team channel;VALUE=URI:${TEAM}\r\n`
  )
  expect(vevent).toContain(`LOCATION:${TEAM}\r\n`)
  expect(vevent).toContain(`DESCRIPTION:Join: ${TEAM}\\n\\nAgenda\r\n`)

  // It opens as typed, editable, with Join; Join opens the room in a tab of
  // its own, which cannot reach this page and is not told of it
  const event = month(page).getByRole('button', { name: /Stand-up/ })
  await event.click()
  await expect(dialog(page).getByLabel('Title')).toBeEnabled()
  await expect(dialog(page).getByLabel('Location')).toHaveValue('')
  await expect(dialog(page).getByLabel('Notes')).toHaveValue('Agenda')
  await expect(meetingPicker(page)).toHaveValue(`room:${team}`)
  await expect(dialog(page)).toContainText(
    'Open the chat, then press Start or Join.'
  )
  const join = dialog(page).getByRole('button', { name: 'Join on oc.app' })
  expect(await joined(page, join)).toEqual({
    url: TEAM,
    opener: false,
    referrer: '',
  })

  // The mailbox's room instead, with a place of its own
  await meetingPicker(page).selectOption(`room:${tower}`)
  await dialog(page).getByLabel('Location').fill('Room 2')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  vevent = await storedEvent()
  expect(vevent).toContain(`LABEL=ATT TowerChain;VALUE=URI:${TOWER}\r\n`)
  expect(vevent).toContain('LOCATION:Room 2\r\n')
  expect(vevent).not.toContain(TEAM)

  // None: no meeting left in the event
  await event.click()
  await expect(meetingPicker(page)).toHaveValue(`room:${tower}`)
  await meetingPicker(page).selectOption('none')
  await expect(dialog(page).getByRole('button', { name: /^Join/ })).toHaveCount(
    0
  )
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  vevent = await storedEvent()
  expect(vevent).not.toContain('CONFERENCE')
  expect(vevent).not.toContain('oc.app')
  expect(vevent).toContain('DESCRIPTION:Agenda\r\n')
  await context.close()
})

test('a direct chat with me needs an OpenChat user id, and a pasted link must be https', async ({
  browser,
}) => {
  await noRooms()
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  const rooms = page.getByRole('dialog', { name: 'Meeting rooms' })
  await page.getByRole('button', { name: 'Meeting rooms' }).click()
  const id = rooms.getByLabel('OpenChat user id', { exact: true })
  await id.fill('not an id')
  await rooms.getByRole('button', { name: 'Save OpenChat user id' }).click()
  await expect(rooms.getByRole('alert')).toContainText(
    'An OpenChat user id looks like'
  )
  // The profile link is taken for the id
  await id.fill(`https://oc.app/chats/user/${OPENCHAT_USER}`)
  await rooms.getByRole('button', { name: 'Save OpenChat user id' }).click()
  await expect(rooms.getByRole('status')).toHaveText(
    'Your OpenChat user id is saved.'
  )
  await expect(id).toHaveValue(OPENCHAT_USER)
  const alice = await asAlice()
  expect((await alice.mail_meeting_rooms('alice')).openchat).toBe(OPENCHAT_USER)
  await rooms.getByRole('button', { name: 'Close' }).click()

  await addEvent(page, 'Coffee', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
    await meetingPicker(p).selectOption('direct')
  })
  const direct = `https://oc.app/chats/user/${OPENCHAT_USER}`
  expect(await storedEvent()).toContain(`LABEL=OpenChat;VALUE=URI:${direct}`)
  // Its organizer's Join would open a chat with themselves: they are told
  // where the call starts
  const event = month(page).getByRole('button', { name: /Coffee/ })
  await event.click()
  await expect(meetingPicker(page)).toHaveValue('direct')
  await expect(dialog(page)).toContainText(
    'A direct chat with you: at meeting time, open your chat with the guest in OpenChat and press Start.'
  )

  // A pasted link is checked before the save
  await meetingPicker(page).selectOption('paste')
  for (const bad of [
    'http://meet.example/room',
    'javascript:alert(1)',
    'https://oc.app@meet.example/room',
    // Hosts and ports a browser cannot open
    'https://a.123/room',
    'https://999.1.1.1/room',
    'https://meet.example:99999/room',
  ]) {
    await dialog(page).getByLabel('Meeting link').fill(bad)
    await dialog(page).getByRole('button', { name: 'Save' }).click()
    await expect(dialog(page).getByRole('alert')).toContainText(
      'Paste a meeting link that starts with https://'
    )
  }
  await dialog(page).getByLabel('Meeting link').fill('https://meet.example/r/1')
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  expect(await storedEvent()).toContain(
    'LABEL=meet.example;VALUE=URI:https://meet.example/r/1'
  )
  await event.click()
  await expect(meetingPicker(page)).toHaveValue('paste')
  await expect(dialog(page).getByLabel('Meeting link')).toHaveValue(
    'https://meet.example/r/1'
  )
  await expect(dialog(page)).toContainText('Opens meet.example.')

  // Someone else's direct chat is not the organizer's own
  const other = 'https://oc.app/chats/user/ryjl3-tyaaa-aaaaa-aaaba-cai'
  await dialog(page).getByLabel('Meeting link').fill(other)
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  await event.click()
  await expect(meetingPicker(page)).toHaveValue('paste')
  await expect(dialog(page)).toContainText(
    'Opens oc.app. Open the chat, then press Start or Join.'
  )
  await expect(dialog(page)).not.toContainText('A direct chat with you')
  await context.close()
})

test("a mailbox's rooms are members only unless the invite code is given, and set the preset", async ({
  browser,
}) => {
  await noRooms()
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'Meeting rooms' }).click()
  const rooms = page.getByRole('dialog', { name: 'Meeting rooms' })
  await rooms.getByRole('button', { name: 'Add room' }).click()
  await rooms.getByLabel('Room name').fill('Tower')
  await rooms.getByLabel('Room link').fill('https://evil.example/group/x')
  await rooms.getByRole('button', { name: 'Save room' }).click()
  await expect(rooms.getByRole('alert')).toContainText(
    'Paste the OpenChat link of a group, a community channel or a user'
  )
  // The name's limit is in bytes, which a letter beyond A to Z takes more of
  await rooms.getByLabel('Room name').fill('é'.repeat(33))
  await rooms.getByLabel('Room link').fill(TOWER)
  await rooms.getByRole('button', { name: 'Save room' }).click()
  await expect(rooms.getByRole('alert')).toContainText('at most 64 bytes')
  await rooms.getByLabel('Room name').fill('Tower')
  // Pasted with its invite code, it is members only at first
  await rooms.getByLabel('Room link').fill(`${TOWER}?code=1a2b3c`)
  // Held while it saves, so that no edit made meanwhile is lost
  let saved = () => {}
  const saving = new Promise<void>((resolve) => (saved = resolve))
  await page.route(updateCalls, async (route) => {
    await saving
    await route.fallback()
  })
  const give = rooms.getByLabel('Give guests the invite code')
  await expect(give).not.toBeChecked()
  await expect(rooms).toContainText('Members only:')
  await rooms.getByRole('button', { name: 'Save room' }).click()
  await expect(rooms.getByLabel('Room name')).toBeDisabled()
  await expect(rooms.getByLabel('Room link')).toBeDisabled()
  saved()
  await page.unroute(updateCalls)
  const list = rooms.getByRole('list', { name: 'Rooms of alice@' + DOMAIN })
  await expect(list).toContainText('members only')
  const alice = await asAlice()
  let stored = await alice.mail_meeting_rooms('alice')
  expect(stored.mailbox.map((r) => r.link)).toEqual([TOWER])

  // Given the invite code, with the warning that comes with it
  await list.getByRole('button', { name: 'Edit room: Tower' }).click()
  await rooms.getByLabel('Room link').fill(`${TOWER}?code=1a2b3c`)
  await rooms.getByLabel('Give guests the invite code').check()
  await expect(rooms.locator('.warning')).toHaveText(
    'Anyone the invitation reaches can then join the group, also someone it is passed on to.'
  )
  await rooms.getByRole('button', { name: 'Save room' }).click()
  await expect(list).toContainText('invite link')
  stored = await alice.mail_meeting_rooms('alice')
  expect(stored.mailbox.map((r) => r.link)).toEqual([`${TOWER}?code=1a2b3c`])
  const tower = stored.mailbox[0].id
  // Another code pasted is not given out until that is chosen again
  await list.getByRole('button', { name: 'Edit room: Tower' }).click()
  await expect(rooms.getByLabel('Give guests the invite code')).toBeChecked()
  await rooms.getByLabel('Room link').fill(`${TOWER}?code=9z9z`)
  await expect(
    rooms.getByLabel('Give guests the invite code')
  ).not.toBeChecked()
  await rooms.getByRole('button', { name: 'Cancel' }).click()

  // Not chosen, it shows as the one None
  const preset = rooms.getByLabel('New events start with')
  await expect(preset).toHaveValue('1:0')
  await expect(preset.locator('option', { hasText: /^None/ })).toHaveCount(1)
  await expect(preset.locator('option[value="0:0"]')).toHaveCount(0)

  // The mailbox's new events start with it
  // The dialog stays open until the rooms are read again after the change
  const release = await holdRooms(page)
  const reading = page.waitForRequest(
    (r) => queries.test(r.url()) && roomsQuery(r.postDataBuffer())
  )
  await preset.selectOption(`3:${tower}`)
  // The preset is stored and the rooms are being read again: still busy
  await reading
  await expect(rooms.getByRole('button', { name: 'Close' })).toBeDisabled()
  release()
  await expect(rooms.getByRole('button', { name: 'Close' })).toBeEnabled()
  await page.unroute(queries)
  await expect(rooms.getByRole('status')).toHaveText(
    'New events start with that.'
  )
  expect((await alice.mail_meeting_rooms('alice')).preset).toEqual({
    kind: 3n,
    room: tower,
  })
  await rooms.getByRole('button', { name: 'Close' }).click()
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(meetingPicker(page)).toHaveValue(`room:${tower}`)
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // Deleted, it is gone from the list, and new events start with no
  // meeting rather than with a room the mailbox did not choose
  // With a room of everyone's, which new events do not start with either
  adminRoom('Team channel', TEAM)
  await page.getByRole('button', { name: 'Meeting rooms' }).click()
  await list.getByRole('button', { name: 'Delete room: Tower' }).click()
  await expect(rooms).toContainText('No rooms yet.')
  expect((await alice.mail_meeting_rooms('alice')).preset.kind).toBe(1n)
  await rooms.getByRole('button', { name: 'Close' }).click()
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(meetingPicker(page)).toHaveValue('none')
  await context.close()
})

// The webmail's update calls, which a test holds
const updateCalls = /\/api\/v\d\/canister\/[^/]+\/call$/

// The webmail's query of the meeting rooms, which a test holds or fails
const queries = /\/api\/v\d\/canister\/[^/]+\/query$/
const roomsQuery = (body: Buffer | null) =>
  body !== null && body.includes('mail_meeting_rooms')

// Holds the webmail's query of the meeting rooms until the returned
// function lets it go
async function holdRooms(page: Page): Promise<() => void> {
  let release = () => {}
  const held = new Promise<void>((resolve) => (release = resolve))
  await page.route(queries, async (route) => {
    if (roomsQuery(route.request().postDataBuffer())) await held
    await route.fallback()
  })
  return release
}

test('before the meeting rooms load, a stored meeting stays as it is and a new event has none', async ({
  browser,
}) => {
  await noRooms()
  const team = adminRoom('Team channel', TEAM)
  const kept = `CONFERENCE;FEATURE=VIDEO;LABEL=Team channel;VALUE=URI:${TEAM}\r\n`
  const { context, page } = await signedIn(browser, USER_A)

  // Held: a new event saved meanwhile has no meeting
  const release = await holdRooms(page)
  await openCalendar(page)
  await addEvent(page, 'Early', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
  })
  expect(await storedEvent()).not.toContain('CONFERENCE')
  release()
  await month(page).getByRole('button', { name: /Early/ }).click()
  await meetingPicker(page).selectOption(`room:${team}`)
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page)).toBeHidden()
  expect(await storedEvent()).toContain(kept)
  await context.close()

  // Held again: a stored meeting is saved as it is, with its room's name,
  // and a link typed meanwhile stays when they come
  const again = await signedIn(browser, USER_A)
  const late = await holdRooms(again.page)
  await openCalendar(again.page)
  await month(again.page).getByRole('button', { name: /Early/ }).click()
  await dialog(again.page).getByLabel('Title').fill('Early, moved')
  await dialog(again.page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(again.page)).toBeHidden()
  expect(await storedEvent()).toContain(kept)
  await month(again.page).getByRole('button', { name: /Early/ }).click()
  await dialog(again.page)
    .getByLabel('Meeting link')
    .fill('https://meet.example/r/2')
  late()
  await expect(meetingPicker(again.page)).toHaveValue('paste')
  await expect(dialog(again.page).getByLabel('Meeting link')).toHaveValue(
    'https://meet.example/r/2'
  )
  await dialog(again.page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(again.page)).toBeHidden()
  expect(await storedEvent()).toContain('VALUE=URI:https://meet.example/r/2')
  await again.context.close()

  // Failed: the error shows, with neither a list nor a wait for one, and
  // events save as while they load
  const failed = await signedIn(browser, USER_A)
  await failed.page.route(queries, (route) =>
    roomsQuery(route.request().postDataBuffer())
      ? route.abort()
      : route.fallback()
  )
  await openCalendar(failed.page)
  await failed.page.getByRole('button', { name: 'Meeting rooms' }).click()
  const rooms = failed.page.getByRole('dialog', { name: 'Meeting rooms' })
  await expect(rooms.getByRole('alert')).toBeVisible({ timeout: 30_000 })
  await expect(rooms).not.toContainText('Loading the rooms')
  await expect(rooms).not.toContainText('None.')
  await rooms.getByRole('button', { name: 'Close' }).click()
  await month(failed.page).getByRole('button', { name: /Early/ }).click()
  await dialog(failed.page).getByLabel('Title').fill('Early, again')
  await dialog(failed.page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(failed.page)).toBeHidden()
  expect(await storedEvent()).toContain(
    'LABEL=meet.example;VALUE=URI:https://meet.example/r/2'
  )
  await failed.context.close()
})

test("a channel's invite link, as OpenChat gives it, is stored without the inviter's id", async ({
  browser,
}) => {
  await noRooms()
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'Meeting rooms' }).click()
  const rooms = page.getByRole('dialog', { name: 'Meeting rooms' })
  await rooms.getByRole('button', { name: 'Add room' }).click()
  await rooms.getByLabel('Room name').fill('Public')
  // With a code after the inviter's id, the code is still seen, and is not
  // given to guests unless that is chosen
  await rooms
    .getByLabel('Room link')
    .fill(`${TEAM}/?ref=${OPENCHAT_USER}&code=K9`)
  await expect(
    rooms.getByLabel('Give guests the invite code')
  ).not.toBeChecked()
  await rooms.getByRole('button', { name: 'Save room' }).click()
  const list = rooms.getByRole('list', { name: 'Rooms of alice@' + DOMAIN })
  await expect(list).toContainText('Public')
  const alice = await asAlice()
  expect(
    (await alice.mail_meeting_rooms('alice')).mailbox.map((r) => r.link)
  ).toEqual([TEAM])
  await context.close()
})

test('an invite code taken off is not given out while the rooms cannot be read again', async ({
  browser,
}) => {
  await noRooms()
  const alice = await asAlice()
  const id = await alice.mail_meeting_room_put('alice', {
    id: 0n,
    name: 'Tower',
    link: `${TOWER}?code=1a2b3c`,
  })
  await alice.mail_meeting_preset_set('alice', { kind: 3n, room: id })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'Meeting rooms' }).click()
  const rooms = page.getByRole('dialog', { name: 'Meeting rooms' })
  const list = rooms.getByRole('list', { name: 'Rooms of alice@' + DOMAIN })
  await expect(list).toContainText('invite link')

  // Members only from now on, and the rooms cannot be read again
  await page.route(queries, (route) =>
    roomsQuery(route.request().postDataBuffer())
      ? route.abort()
      : route.fallback()
  )
  await list.getByRole('button', { name: 'Edit room: Tower' }).click()
  await rooms.getByLabel('Give guests the invite code').uncheck()
  await rooms.getByRole('button', { name: 'Save room' }).click()
  await expect(rooms.getByRole('alert')).toBeVisible({ timeout: 30_000 })
  expect((await alice.mail_meeting_rooms('alice')).mailbox[0].link).toBe(TOWER)
  await rooms.getByRole('button', { name: 'Close' }).click()

  // A new event has no room from the list read before
  await addEvent(page, 'Later', async (p) => {
    await dialog(p).getByLabel('Start date').fill(third)
    await expect(meetingPicker(p)).toHaveValue('none')
  })
  expect(await storedEvent()).not.toContain('code=')
  await context.close()
})

test('a room deleted while the rooms load again is not dropped from an event unsaid', async ({
  browser,
}) => {
  await noRooms()
  const team = adminRoom('Team channel', TEAM)
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await expect(
    meetingPicker(page).locator(`option[value="room:${team}"]`)
  ).toHaveCount(1)
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  // Deleted while the bar's Refresh reads the rooms again
  const release = await holdRooms(page)
  backend('admin_meeting_room_delete', `(${team} : nat64)`)
  await refreshList(page)
  await page.getByRole('button', { name: 'New event', exact: true }).click()
  await dialog(page).getByLabel('Title').fill('Gone')
  await dialog(page).getByLabel('Start date').fill(third)
  await meetingPicker(page).selectOption(`room:${team}`)
  release()
  // The form has the rooms read again, without the one picked
  await expect(
    meetingPicker(page).locator(`option[value="room:${team}"]`)
  ).toHaveCount(0)
  await dialog(page).getByRole('button', { name: 'Save' }).click()
  await expect(dialog(page).getByRole('alert')).toHaveText(
    'The Video meeting picked is gone. Pick another.'
  )
  await context.close()
})

test("a received invitation's meeting link shows Join with its host, a bad one none", async ({
  browser,
}) => {
  await invite('e2e-meeting', 'Remote review', {
    extra: [
      'CONFERENCE;VALUE=URI;FEATURE=VIDEO;LABEL=Review:https://meet.example/r/9',
    ],
  })
  await invite('e2e-bad-meeting', 'Odd review', {
    extra: ['CONFERENCE;VALUE=URI:https://oc.app@meet.example/r/9'],
  })
  const { context, page } = await signedIn(browser, USER_A)
  await openCalendar(page)
  await month(page)
    .getByRole('button', { name: /Remote review/ })
    .click()
  await expect(dialog(page).getByLabel('Title')).toBeDisabled()
  await expect(meetingPicker(page)).toHaveCount(0)
  await expect(dialog(page)).toContainText('Opens meet.example.')
  const join = dialog(page).getByRole('button', {
    name: 'Join on meet.example',
  })
  expect((await joined(page, join)).url).toBe('https://meet.example/r/9')
  await dialog(page).getByRole('button', { name: 'Close' }).click()

  await month(page)
    .getByRole('button', { name: /Odd review/ })
    .click()
  await expect(dialog(page)).toContainText('Invitation from')
  await expect(dialog(page).getByRole('button', { name: /^Join/ })).toHaveCount(
    0
  )
  await context.close()
})
