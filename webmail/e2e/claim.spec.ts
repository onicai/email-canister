// The one-time link of a new deployment, on a backend that was installed with
// the hash of its code.

import { createHash } from 'node:crypto'
import { expect, type Browser, type Page, test } from '@playwright/test'
import { env } from './local'
import {
  backend,
  DOMAIN,
  freshBackend,
  principalOf,
  USER_A,
  USER_B,
  USER_C,
} from './support'

const CODE = '0123456789abcdef0123456789abcdef'

test.describe.configure({ mode: 'serial' })

function installed() {
  const hash = createHash('sha256').update(CODE).digest()
  const blob = Array.from(
    hash,
    (b) => `\\${b.toString(16).padStart(2, '0')}`
  ).join('')
  freshBackend({
    onboard: false,
    settings: [
      '--args',
      `(record { domain = "${DOMAIN}"; claim_hash = blob "${blob}" })`,
    ],
  })
}

test.beforeAll(installed)

async function follow(browser: Browser, link: string, seed?: string) {
  const context = await browser.newContext()
  if (seed)
    await context.addInitScript(
      (value) => window.sessionStorage.setItem('e2e-seed', value),
      seed
    )
  const page = await context.newPage()
  await page.goto(`${env.url}/${link}`)
  return { context, page }
}

const refusal = (page: Page) =>
  page.getByRole('heading', { name: 'This link does not work' })

test('a wrong link makes nobody the administrator', async ({ browser }) => {
  const { context, page } = await follow(browser, '#claim=a-guess', USER_B)
  await expect(refusal(page)).toBeVisible()
  await page.getByRole('button', { name: 'Go on to the webmail' }).click()
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  await context.close()
})

test('the link makes who signs in the administrator, once', async ({
  browser,
}) => {
  const { context, page } = await follow(browser, `#claim=${CODE}`)
  await expect(page.getByRole('status')).toContainText(
    'makes you the administrator'
  )
  // Not in the address, where a history or a screenshot would keep it
  expect(page.url()).not.toContain(CODE)
  await page.evaluate(
    (seed) => window.sessionStorage.setItem('e2e-seed', seed),
    USER_A
  )
  await page
    .getByRole('button', { name: 'Sign in with Internet Identity' })
    .click()
  await expect(page.getByTestId('welcome')).toBeVisible()
  expect(backend('admin_people')).toContain(principalOf(USER_A))
  // The role is there without the link, and the welcome is not
  await page.reload()
  await expect(
    page.getByRole('heading', { name: 'Administration' })
  ).toBeVisible()
  await expect(page.getByTestId('welcome')).toHaveCount(0)
  await context.close()

  const other = await follow(browser, `#claim=${CODE}`, USER_C)
  await expect(refusal(other.page)).toBeVisible()
  await other.context.close()
  expect(backend('admin_people')).not.toContain(principalOf(USER_C))
})

test('a link opened over the webmail works too, also when the answer is lost', async ({
  browser,
}) => {
  installed()
  const { context, page } = await follow(browser, '', USER_A)
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  // The call goes through, but its answer does not
  let lost = 0
  await page.route('**/api/v*/canister/*/call', async (route) => {
    await route.fetch()
    lost++
    await route.fulfill({ status: 400, body: 'lost' })
  })
  await page.evaluate((code) => {
    window.location.hash = `claim=${code}`
  }, CODE)
  await expect(page.getByTestId('welcome')).toBeVisible()
  expect(lost).toBeGreaterThan(0)
  expect(page.url()).not.toContain(CODE)
  await context.close()
})
