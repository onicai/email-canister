// The webmail tests of changes that show at once, before the canister has made
// them: a star, Keep forever, read and unread.
// Each spec file runs on a backend of its own (freshBackend in support.ts).

import { expect, type Page, test } from '@playwright/test'
import {
  asAlice,
  deliver,
  FLAG_FLAGGED,
  FLAG_SEEN,
  freshBackend,
  hold,
  menuItem,
  messageRow,
  navItem,
  reader,
  rowAction,
  rowBox,
  searchShows,
  signedIn,
  signedInPhone,
  swipeRow,
  undo,
  USER_A,
  waitDrained,
  watch,
} from './support'

test.beforeAll(() => freshBackend())

const unread = (page: Page) => page.locator('button.message.unread')
const named = (page: Page, name: string) =>
  page.getByRole('button', { name, exact: true })

// Nothing shows a change under way: no spinner, and no bar, which would take
// less than this to show
async function nothingBusy(page: Page): Promise<void> {
  await page.waitForTimeout(500)
  await expect(page.locator('[aria-busy]')).toHaveCount(0)
  await expect(page.getByTestId('busy-bar')).toHaveCount(0)
}

// The one message found by `query`, as stored
async function storedAs(query: string) {
  const alice = await asAlice()
  const { items } = await alice.mail_search('alice', {
    query,
    folder: 0n,
    cursor: [],
    limit: 1n,
  })
  return items[0]
}

test('a star and Keep forever show at once, and can be taken back before they are stored', async ({
  browser,
}) => {
  deliver({ subject: 'Instant ibis', body: '<p>An ibis.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'ibis', 'Instant ibis', 1)
  const calls = watch(page, 'mail_set_flags')
  const flagging = await hold(page, 'mail_set_flags')
  const keeping = await hold(page, 'mail_keep')
  await named(page, 'Star Instant ibis').click()
  await expect(named(page, 'Unstar Instant ibis')).toHaveAttribute(
    'aria-pressed',
    'true'
  )
  await rowAction(page, 'Instant ibis', 'Keep forever')
  await expect(named(page, 'Stop keeping: Instant ibis')).toBeVisible()
  await nothingBusy(page)
  // Taken off again: the second waits, so that the canister gets them in order
  await named(page, 'Unstar Instant ibis').click()
  await expect(named(page, 'Star Instant ibis')).toBeVisible()
  await page.waitForTimeout(500)
  expect(calls).toHaveLength(1)
  expect((await storedAs('ibis')).flags & FLAG_FLAGGED).toBe(0n)

  flagging.release()
  keeping.release()
  await expect.poll(() => calls.length).toBe(2)
  await expect.poll(async () => (await storedAs('ibis')).kept).toBe(true)
  await expect
    .poll(async () => (await storedAs('ibis')).flags & FLAG_FLAGGED)
    .toBe(0n)
  await expect(named(page, 'Star Instant ibis')).toBeVisible()
  // As stored, after a new start
  await page.waitForTimeout(1_000)
  await page.reload()
  await expect(named(page, 'Star Instant ibis')).toBeVisible()
  await context.close()
})

test('a change shown at once that is refused goes back as it was, with the reason: on its page, or in a note once that is gone', async ({
  browser,
}) => {
  deliver({ subject: 'Instant eider', body: '<p>An eider.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'eider', 'Instant eider', 1)
  const refusing = await hold(page, 'mail_set_flags', { refuse: true })
  await named(page, 'Star Instant eider').click()
  // Opened while it is under way, the message has the star too
  await messageRow(page, 'Instant eider').click()
  await expect(
    reader(page).getByRole('button', { name: 'Unstar' })
  ).toBeVisible()
  refusing.release()
  await expect(
    page.getByRole('region', { name: 'Messages' }).getByRole('alert')
  ).toBeVisible()
  await expect(named(page, 'Star Instant eider')).toBeVisible()
  await expect(
    reader(page).getByRole('button', { name: 'Star', exact: true })
  ).toBeVisible()

  const keeping = await hold(page, 'mail_keep', { refuse: true })
  await reader(page).getByRole('button', { name: 'Keep forever' }).click()
  await expect(
    reader(page).getByRole('button', { name: 'Stop keeping' })
  ).toBeVisible()
  await navItem(page, 'Sent')
  keeping.release()
  await expect(page.getByTestId('toast')).toContainText(
    'A change was not saved: '
  )
  await context.close()
})

test('at phone width a refusal that comes while a message is open shows in a note', async ({
  browser,
}) => {
  deliver({ subject: 'Instant gannet', body: '<p>A gannet.</p>' })
  await waitDrained()
  const { context, page } = await signedInPhone(browser, USER_A)
  await expect(messageRow(page, 'Instant gannet')).toBeVisible()
  const refusing = await hold(page, 'mail_set_flags', { refuse: true })
  await named(page, 'Star Instant gannet').click()
  await messageRow(page, 'Instant gannet').click()
  await expect(reader(page)).toBeVisible()
  refusing.release()
  await expect(page.getByTestId('toast')).toContainText(
    'A change was not saved: '
  )
  await context.close()
})

test('a Delete waits for the Keep forever before it, so its Undo keeps the message again', async ({
  browser,
}) => {
  deliver({ subject: 'Instant jay', body: '<p>A jay.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'jay', 'Instant jay', 1)
  const moves = watch(page, 'mail_move')
  const keeping = await hold(page, 'mail_keep')
  await rowAction(page, 'Instant jay', 'Keep forever')
  await rowAction(page, 'Instant jay', 'Stop keeping')
  await rowAction(page, 'Instant jay', 'Keep forever')
  await rowAction(page, 'Instant jay', 'Delete')
  await page.waitForTimeout(500)
  expect(moves).toHaveLength(0)
  keeping.release()
  await expect(page.getByTestId('toast')).toHaveText(/moved to Trash/)
  await undo(page)
  await expect(messageRow(page, 'Instant jay')).toHaveCount(1)
  await expect.poll(async () => (await storedAs('jay'))?.kept).toBe(true)
  await context.close()
})

test('a message another member kept meanwhile shows as kept once this one keeps it too, in the list and the reader', async ({
  browser,
}) => {
  deliver({ subject: 'Instant knot', body: '<p>A knot.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'knot', 'Instant knot', 1)
  await messageRow(page, 'Instant knot').click()
  await expect(page.getByTestId('subject')).toHaveText('Instant knot')
  const alice = await asAlice()
  await alice.mail_keep('alice', [(await storedAs('knot')).uid], true)
  const keeping = await hold(page, 'mail_keep', { late: true })
  await rowAction(page, 'Instant knot', 'Keep forever')
  await keeping.seen
  keeping.release()
  // Longer than the reply takes to show
  await page.waitForTimeout(2_000)
  await expect(
    reader(page).getByRole('button', { name: 'Stop keeping' })
  ).toBeVisible()
  await expect(named(page, 'Stop keeping: Instant knot')).toHaveAttribute(
    'aria-pressed',
    'true'
  )
  await context.close()
})

test('a star taken off while its message loads stays off, though the reply still has it', async ({
  browser,
}) => {
  deliver({ subject: 'Instant plover', body: '<p>A plover.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'plover', 'Instant plover', 1)
  const { uid } = await storedAs('plover')
  const flagging = await hold(page, 'mail_set_flags')
  await named(page, 'Star Instant plover').click()
  await named(page, 'Unstar Instant plover').click()
  // The message's load reads it between the two, as stored then
  const alice = await asAlice()
  await alice.mail_set_flags('alice', [uid], FLAG_FLAGGED, 0n)
  const loading = await hold(page, 'mail_get', { late: true })
  await messageRow(page, 'Instant plover').click()
  await loading.seen
  flagging.release()
  await expect
    .poll(async () => (await storedAs('plover')).flags & FLAG_FLAGGED)
    .toBe(0n)
  await page.waitForTimeout(1_000)
  loading.release()
  await expect(page.getByTestId('subject')).toHaveText('Instant plover')
  await expect(named(page, 'Star Instant plover')).toBeVisible()
  await context.close()
})

test('a message opened is read at once; marked unread it closes at once, and opened again it is read', async ({
  browser,
}) => {
  deliver({ subject: 'Instant avocet', body: '<p>An avocet.</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await searchShows(page, 'avocet', 'Instant avocet', 1)
  await expect(unread(page)).toHaveCount(1)
  const reading = await hold(page, 'mail_set_flags')
  await messageRow(page, 'Instant avocet').click()
  await expect(unread(page)).toHaveCount(0)
  expect((await storedAs('avocet')).flags & FLAG_SEEN).toBe(0n)
  reading.release()
  await expect
    .poll(async () => (await storedAs('avocet')).flags & FLAG_SEEN)
    .toBe(FLAG_SEEN)

  const calls = watch(page, 'mail_set_flags')
  const unreading = await hold(page, 'mail_set_flags')
  await menuItem(page, 'More actions', 'Mark unread')
  await expect(reader(page)).toHaveCount(0)
  await expect(unread(page)).toHaveCount(1)
  await nothingBusy(page)
  await messageRow(page, 'Instant avocet').click()
  await expect(unread(page)).toHaveCount(0)
  unreading.release()
  await expect.poll(() => calls.length).toBe(2)
  await expect
    .poll(async () => (await storedAs('avocet')).flags & FLAG_SEEN)
    .toBe(FLAG_SEEN)
  await expect(unread(page)).toHaveCount(0)
  await context.close()
})

test('ticked messages and a swipe show their change at once too', async ({
  browser,
}) => {
  for (const n of [1, 2])
    deliver({ subject: `Instant dunlin ${n}`, body: '<p>A dunlin.</p>' })
  await waitDrained()
  // A swipe to the right is Keep forever
  const alice = await asAlice()
  await alice.mail_swipes_set({ left: 0n, right: 2n })
  const { context, page } = await signedIn(browser, USER_A, { hasTouch: true })
  await searchShows(page, 'dunlin', 'Instant dunlin', 2)
  const flagging = await hold(page, 'mail_set_flags')
  for (const n of [1, 2]) await rowBox(page, `Instant dunlin ${n}`).check()
  await page
    .getByRole('toolbar', { name: 'Selected messages' })
    .getByRole('button', { name: 'Mark read' })
    .click()
  await expect(unread(page)).toHaveCount(0)
  await nothingBusy(page)
  for (const n of [1, 2]) await rowBox(page, `Instant dunlin ${n}`).uncheck()
  flagging.release()

  const keeping = await hold(page, 'mail_keep')
  await swipeRow(page, 'Instant dunlin 1', 0.6)
  await expect(page.getByRole('img', { name: 'Kept forever' })).toHaveCount(1)
  await nothingBusy(page)
  keeping.release()
  await expect.poll(async () => (await storedAs('dunlin 1')).kept).toBe(true)
  await context.close()
})

test('sent mail is kept at once too, and goes back when that is refused', async ({
  browser,
}) => {
  const alice = await asAlice()
  await alice.mail_send('alice', {
    client_id: crypto.randomUUID(),
    to: ['friend@example.org'],
    cc: [],
    bcc: [],
    subject: 'Instant osprey',
    html_body: '<p>An osprey.</p>',
    attachments: [],
  })
  const { context, page } = await signedIn(browser, USER_A)
  await navItem(page, 'Sent')
  await messageRow(page, 'Instant osprey').click()
  const keep = reader(page).getByRole('button', { name: 'Keep forever' })
  const stop = reader(page).getByRole('button', { name: 'Stop keeping' })
  const refusing = await hold(page, 'mail_outbox_keep', { refuse: true })
  await keep.click()
  await expect(stop).toBeVisible()
  await nothingBusy(page)
  refusing.release()
  await expect(reader(page).getByRole('alert')).toBeVisible()
  await expect(keep).toBeVisible()
  await context.close()
})
