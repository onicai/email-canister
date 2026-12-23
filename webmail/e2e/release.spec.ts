// The notice of a newer release than the one that runs: who sees what, where,
// and when there is none.

import { expect, test, type Locator, type Page } from '@playwright/test'

import { newerRelease } from '../src/version'
import {
  ADMIN,
  appBar,
  backend,
  backInView,
  drawer,
  freshBackend,
  nav,
  openDrawer,
  serveNewer,
  signedIn,
  signedInPhone,
  updateBanner,
  USER_A,
} from './support'

test.describe.configure({ mode: 'serial' })

test.beforeAll(() => freshBackend())
test.afterEach(() => backend('dev_release_set', '("")'))

const NEWEST = '99.0.0'
const GITHUB = 'https://github.com/onicai/email-canister'

const notice = (scope: Page | Locator) => scope.getByTestId('release-notice')
const publish = (version: string) =>
  backend('dev_release_set', `("${version}")`)

test('a release is newer by its numbers, and only a full one counts', () => {
  expect(newerRelease(['1.2.3', '1.2.3'], '1.3.0')).toBe('1.3.0')
  expect(newerRelease(['1.9.0', '1.9.0'], '1.10.0')).toBe('1.10.0')
  expect(newerRelease(['1.10.0', '1.10.0'], '1.9.0')).toBeNull()
  expect(newerRelease(['1.3.0', '1.3.0'], '1.3.0')).toBeNull()
  // Either part behind is an upgrade not finished
  expect(newerRelease(['1.3.0', '1.2.3'], '1.3.0')).toBe('1.3.0')
  expect(newerRelease(['1.2.3', '1.3.0'], '1.3.0')).toBe('1.3.0')
  // A candidate comes before its release, in npm's writing and the backend's
  expect(newerRelease(['1.3.0-rc2', '1.3.0rc2'], '1.3.0')).toBe('1.3.0')
  expect(newerRelease(['1.3.0-rc2', '1.3.0rc2'], '1.2.9')).toBeNull()
  expect(newerRelease(['1.2.3', '1.2.3'], '1.3.0rc1')).toBeNull()
  // The dev server, an earlier backend, and what is no version
  expect(newerRelease(['1.2.3-dev', '1.2.3'], '1.3.0')).toBeNull()
  expect(newerRelease(['1.2.3', undefined], '1.3.0')).toBeNull()
  for (const text of [undefined, '', '1.3', 'v1.3.0', '1.3.0/../x', '1.3.0 '])
    expect(newerRelease(['1.2.3', '1.2.3'], text)).toBeNull()
})

test('a member is asked to tell their administrator, and an admin gets the links', async ({
  browser,
}) => {
  publish(NEWEST)
  const user = await signedIn(browser, USER_A)
  await expect(notice(nav(user.page))).toHaveText(
    `Upgrade available: email-canister v${NEWEST}. Please let your administrator know.`
  )
  await expect(notice(user.page).getByRole('link')).toHaveCount(0)
  // It took no focus
  expect(
    await user.page.evaluate(() => document.activeElement === document.body)
  ).toBe(true)
  await user.context.close()

  const admin = await signedIn(browser, ADMIN)
  const shown = notice(nav(admin.page))
  await expect(shown).toContainText(`email-canister v${NEWEST}`)
  await expect(shown).not.toContainText('administrator')
  await expect(
    shown.getByRole('link', { name: 'release notes' })
  ).toHaveAttribute('href', `${GITHUB}/releases/tag/v${NEWEST}`)
  await expect(
    shown.getByRole('link', { name: 'upgrade guide' })
  ).toHaveAttribute('href', `${GITHUB}/blob/v${NEWEST}/docs/upgrade-guide.md`)
  await admin.context.close()
})

test('there is no notice without a newer release', async ({ browser }) => {
  publish('0.0.1')
  const { context, page } = await signedIn(browser, USER_A)
  await expect(page.getByTestId('address')).toBeVisible()
  await expect(notice(page)).toHaveCount(0)
  await context.close()
})

test('a page older than the webmail on the server asks for a reload, not an upgrade', async ({
  browser,
}) => {
  publish(NEWEST)
  const { context, page } = await signedIn(browser, USER_A)
  await expect(notice(page)).toBeVisible()
  await serveNewer(page)
  await backInView(page)
  await expect(updateBanner(page)).toBeVisible()
  await expect(notice(page)).toHaveCount(0)
  await context.close()
})

test('the folded navigation shows an icon, which opens it on the notice', async ({
  browser,
}) => {
  publish(NEWEST)
  const { context, page } = await signedIn(browser, USER_A)
  await page.getByRole('button', { name: 'Collapse side panel' }).click()
  await expect(notice(page)).toHaveCount(0)
  await page.getByRole('button', { name: 'Upgrade available' }).click()
  await expect(notice(nav(page))).toBeVisible()
  await context.close()
})

test('on a phone a dot on ☰ says that the drawer holds the notice', async ({
  browser,
}) => {
  publish(NEWEST)
  const { context, page } = await signedInPhone(browser, USER_A)
  const menu = appBar(page).getByRole('button', { name: 'Menu', exact: true })
  await expect(menu).toHaveAttribute(
    'aria-description',
    'An upgrade is available'
  )
  await expect(appBar(page).locator('.menu-dot')).toBeVisible()
  await openDrawer(page)
  await expect(notice(drawer(page))).toBeInViewport()
  await context.close()
})
