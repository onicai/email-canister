// The warning that a mailbox is about to be full: from which percentage, for
// whom, what it says, and which one can be closed.

import { expect, test, type Page } from '@playwright/test'

import { makeRoom, percentFull } from '../src/quota'
import {
  ADMIN,
  asAlice,
  backend,
  deliver,
  drawerItem,
  folder,
  freshBackend,
  joinMailbox,
  messageRow,
  navItem,
  refreshList,
  signedIn,
  signedInPhone,
  USER_A,
  waitDrained,
} from './support'

test.describe.configure({ mode: 'serial' })

test.beforeAll(async () => {
  freshBackend()
  deliver({ subject: 'Heavy heron', body: `<p>${'heron '.repeat(5000)}</p>` })
  await waitDrained()
})

const notice = (page: Page) => page.getByTestId('full-notice')
const closeButton = (page: Page) =>
  notice(page).getByRole('button', { name: 'Close' })

// Gives alice's mailbox the largest quota at which it is `percent` full
async function fill(percent: bigint): Promise<void> {
  const { mailboxes } = await (await asAlice()).mail_me()
  const used = mailboxes.find((m) => m.local === 'alice')!.used_bytes
  const quota = (used * 100n) / percent
  expect((used * 100n) / quota).toBe(percent)
  backend('admin_set_quota', `("alice", ${quota})`)
}

test('the percentage is rounded down, and a mailbox at the most is offered no more room', () => {
  const GIB = 1024n ** 3n
  const full = (used: bigint, quota: bigint) =>
    percentFull({ used_bytes: used, quota_bytes: quota })
  expect(full(799n, 1000n)).toBe(79n)
  expect(full(999n, 1000n)).toBe(99n)
  expect(full(1000n, 1000n)).toBe(100n)
  // A quota lowered below what is there, or to nothing
  expect(full(1500n, 1000n)).toBe(150n)
  expect(full(0n, 0n)).toBe(100n)
  for (const admin of [true, false]) {
    const most = { used_bytes: 0n, quota_bytes: 4n * GIB }
    expect(makeRoom(most, admin)).toBe(
      'To make room, delete mail and empty Trash.'
    )
    expect(makeRoom({ ...most, quota_bytes: 4n * GIB - 1n }, admin)).toContain(
      'more room'
    )
  }
})

test('a member who is no admin is warned at 80%, can close that, and is warned again at 95%, for as long as it lasts', async ({
  browser,
}) => {
  await fill(79n)
  const { context, page } = await signedIn(browser, USER_A)
  await expect(messageRow(page, 'Heavy heron')).toBeVisible()
  await expect(notice(page)).toBeEmpty()

  await fill(80n)
  await refreshList(page)
  await expect(notice(page)).toContainText('This mailbox is 80% full (')
  await expect(notice(page)).toContainText(
    'Once it is full, new mail is refused and nothing can be sent. To make room, delete mail and empty Trash, or ask an admin for more room.'
  )
  // On its other pages too
  await navItem(page, 'Calendar')
  await expect(notice(page)).toContainText('80% full')
  await folder(page, 'Inbox')

  // Closed, it stays closed, also after a reload, until 95%
  await closeButton(page).click()
  await expect(notice(page)).toBeEmpty()
  await fill(94n)
  await page.reload()
  await expect(messageRow(page, 'Heavy heron')).toBeVisible()
  await expect(notice(page)).toBeEmpty()

  await fill(95n)
  await refreshList(page)
  await expect(notice(page)).toContainText('This mailbox is 95% full (')
  await expect(closeButton(page)).toHaveCount(0)

  await fill(100n)
  await refreshList(page)
  await expect(notice(page)).toContainText('This mailbox is full (')
  await expect(notice(page)).toContainText(
    'New mail is refused, and nothing can be sent.'
  )

  // With room again it goes, and the next time it fills up warns again
  await fill(50n)
  await refreshList(page)
  await expect(notice(page)).toBeEmpty()
  await fill(85n)
  await refreshList(page)
  await expect(notice(page)).toContainText('85% full')
  await context.close()
})

test('on a phone the warning is in sight, within the screen', async ({
  browser,
}) => {
  await fill(82n)
  const { context, page } = await signedInPhone(browser, USER_A)
  await expect(notice(page)).toContainText('82% full')
  await expect(closeButton(page)).toBeInViewport({ ratio: 1 })
  await fill(96n)
  await refreshList(page)
  await expect(notice(page)).toContainText('96% full')
  await expect(notice(page)).toBeInViewport({ ratio: 1 })
  expect(
    await page.evaluate(() => document.documentElement.scrollWidth)
  ).toBeLessThanOrEqual(page.viewportSize()!.width)
  await drawerItem(page, 'Retention')
  await expect(notice(page)).toContainText('96% full')
  await context.close()
})

test('an admin is pointed to the Admin page, which has no warning', async ({
  browser,
}) => {
  await fill(82n)
  joinMailbox('alice', ADMIN)
  const { context, page } = await signedIn(browser, ADMIN)
  await expect(notice(page)).toContainText(
    'delete mail and empty Trash, or give it more room on the Admin page.'
  )
  await navItem(page, 'Admin')
  await expect(notice(page)).toHaveCount(0)
  await folder(page, 'Inbox')
  await context.close()
})
