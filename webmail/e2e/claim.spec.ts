// The one-time link of a new deployment, on a backend that was installed with
// the hash of its code.

import { createHash } from 'node:crypto'
import { expect, type Browser, type Page, test } from '@playwright/test'
import { env, icp } from './local'
import {
  backend,
  candidBlob,
  DOMAIN,
  freshBackend,
  principalOf,
  signInAgain,
  stub,
  USER_A,
  USER_B,
  USER_C,
} from './support'

const CODE = '0123456789abcdef0123456789abcdef'

test.describe.configure({ mode: 'serial' })

function installed(more = '') {
  const hash = createHash('sha256').update(CODE).digest()
  const blob = candidBlob(hash)
  freshBackend({
    onboard: false,
    settings: [
      '--args',
      `(record { domain = "${DOMAIN}"; claim_hash = blob "${blob}"; ${more} })`,
    ],
  })
}

test.beforeAll(() => installed())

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

// What the page says of the link; the update banner is an empty status there
const notice = (page: Page) => page.getByRole('status').filter({ hasText: /./ })

const refusal = (page: Page) =>
  page.getByRole('heading', { name: 'This link does not work' })

test('a wrong link makes nobody the administrator', async ({ browser }) => {
  const { context, page } = await follow(browser, '#claim=a-guess', USER_B)
  await expect(refusal(page)).toBeVisible()
  await expect(page.getByRole('alert')).toContainText('for a new one')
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
  await expect(notice(page)).toContainText('makes you the administrator')
  // Not in the address, where a history or a screenshot would keep it
  expect(page.url()).not.toContain(CODE)
  await signInAgain(page, USER_A)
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

test('the link is still there when the webmail could not load at first', async ({
  browser,
}) => {
  const context = await browser.newContext()
  const page = await context.newPage()
  let failing = true
  await page.route('**/settings.json', (route) =>
    failing ? route.fulfill({ status: 503 }) : route.fallback()
  )
  await page.goto(`${env.url}/#claim=${CODE}`)
  await expect(
    page.getByRole('heading', { name: 'The webmail could not load' })
  ).toBeVisible()
  expect(page.url()).not.toContain(CODE)
  // It loads again by itself
  failing = false
  await expect(notice(page)).toContainText('makes you the administrator', {
    timeout: 20_000,
  })
  expect(page.url()).not.toContain(CODE)
  await context.close()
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
  // A call of the Admin page can still be under way, which ends with the page
  await page.unrouteAll({ behavior: 'ignoreErrors' })
  await context.close()
})

test('the link is for the last sign-in, also when an earlier one ends first', async ({
  browser,
}) => {
  installed()
  const { context, page } = await follow(browser, `#claim=${CODE}`)
  // Else the page signs in by itself, as it loads
  await expect(notice(page)).toContainText('makes you the administrator')
  const held: (() => Promise<void>)[] = []
  let holding = true
  await page.route('**/api/v*/canister/*/query', async (route) => {
    if (holding) held.push(() => route.continue())
    else await route.continue()
  })
  await signInAgain(page, USER_A)
  await expect.poll(() => held.length).toBe(1)
  await signInAgain(page, USER_B)
  await expect.poll(() => held.length).toBe(2)
  await held[0]()
  // Time enough for the first one to use the link
  await page.waitForTimeout(2_000)
  holding = false
  await Promise.all(held.slice(1).map((go) => go()))
  await expect(page.getByTestId('welcome')).toBeVisible()
  expect(backend('admin_people')).toContain(principalOf(USER_B))
  expect(backend('admin_people')).not.toContain(principalOf(USER_A))
  await context.close()
})

test('a sign-in that finds the link used up meanwhile is told so', async ({
  browser,
}) => {
  installed()
  const { context, page } = await follow(browser, `#claim=${CODE}`)
  await expect(notice(page)).toContainText('makes you the administrator')
  const held: (() => Promise<void>)[] = []
  await page.route('**/api/v*/canister/*/call', (route) => {
    held.push(() => route.continue())
  })
  await signInAgain(page, USER_A)
  await expect.poll(() => held.length).toBe(1)
  await signInAgain(page, USER_B)
  await expect.poll(() => held.length).toBe(2)
  const answered = page.waitForResponse('**/api/v*/canister/*/call')
  await held[0]()
  await (await answered).finished()
  await expect
    .poll(() => backend('admin_people'), { timeout: 30_000 })
    .toContain(principalOf(USER_A))
  // Time enough for the page to read the first one's answer
  await page.waitForTimeout(2_000)
  await held[1]()
  await expect(refusal(page)).toBeVisible({ timeout: 30_000 })
  await context.close()
})

test('the new administrator sees which DNS records are missing', async ({
  browser,
}) => {
  const webmail = icp('canister', 'status', 'webmail-wasm', '--id-only').trim()
  const website = 'rrkah-fqaaa-aaaaa-aaaaq-cai' // any canister's id
  installed(
    `webmail = opt principal "${webmail}"; domain_canister = opt principal "${website}"`
  )
  // What the bridge needs to send the domain's mail
  const sends = (ready: boolean, state: string, problem = '') => {
    const record = (name: string, kind: string, value: string, more: string) =>
      `record { name = "${name}.${DOMAIN}"; kind = "${kind}"; value = "${value}"; ${more} }`
    const records = [
      record(
        'key1._domainkey',
        'CNAME',
        'key1.sending.example',
        `needed = true; found = ${ready}`
      ),
      record(
        '_dmarc',
        'TXT',
        'v=DMARC1; p=none',
        'needed = false; found = false'
      ),
    ]
    stub(
      'stub_set_domain',
      `(record { ready = ${ready}; state = "${state}"; problem = "${problem}"; records = vec { ${records.join('; ')} } })`
    )
  }
  sends(false, 'records', 'A CNAME record is missing.')
  const service = `GET https://icp0.io/custom-domains/v1/${DOMAIN}`
  const answer = (asked: string, status: number, body: Buffer) => {
    const bytes = candidBlob(body)
    backend(
      'dev_names_answer',
      `("${asked}", ${status} : nat64, blob "${bytes}")`
    )
  }
  const says = (asked: string, status: number, said: object) =>
    answer(asked, status, Buffer.from(JSON.stringify(said)))
  // The two records of a DNS answer: MX, IN, a priority of 10 and a host
  const hosts = (...names: string[]) =>
    Buffer.concat([
      Buffer.from([0, 0, 0x81, 0x80, 0, 0, 0, names.length, 0, 0, 0, 0]),
      ...names.map((name) => {
        const host = Buffer.concat([
          ...name
            .split('.')
            .map((label) =>
              Buffer.concat([Buffer.from([label.length]), Buffer.from(label)])
            ),
          Buffer.from([0]),
        ])
        return Buffer.concat([
          Buffer.from([0, 0, 15, 0, 1, 0, 0, 0, 60, 0, 2 + host.length, 0, 10]),
          host,
        ])
      }),
    ])
  const missing = `missing DNS TXT record at _canister-id.${DOMAIN}`
  says(service, 404, { status: 'error', errors: 'not_found: not found' })
  says(`${service}/validate`, 422, {
    status: 'error',
    errors: `unprocessable_entity: ${missing}`,
  })
  answer('MX boundary.dfinity.network', 200, hosts('mx1.gw', 'mx2.gw'))
  answer(`MX ${DOMAIN}`, 200, hosts('mx1.gw', 'old.example'))

  const { context, page } = await follow(browser, `#claim=${CODE}`, USER_A)
  const domain = page.getByTestId(`name-${DOMAIN}`)
  await expect(domain).toContainText('DNS records are missing or wrong')
  await expect(domain).toContainText(missing)
  await expect(
    domain.getByRole('row', { name: `_canister-id.${DOMAIN}` })
  ).toContainText(website)
  const section = page.getByTestId('domain-names')
  await expect(section).toContainText('Remove these MX records')
  await expect(section).toContainText('10 old.example')
  await expect(section.getByRole('cell', { name: '10 mx2.gw' })).toBeVisible()
  const sending = page.getByTestId('sending-records')
  await expect(sending).toContainText(
    'Sending: DNS records are missing or wrong'
  )
  await expect(sending).toContainText('A CNAME record is missing.')
  await expect(sending.getByRole('table')).toHaveCount(2)
  await expect(
    sending.getByRole('row', { name: `key1._domainkey.${DOMAIN}` })
  ).toContainText('key1.sending.example')

  // A state that the page does not know, and that every object has
  sends(false, '__proto__')
  await expect(async () => {
    await section.getByRole('button', { name: 'Check again' }).click()
    await expect(sending).toContainText('Sending: No answer yet', {
      timeout: 3_000,
    })
  }).toPass({ timeout: 60_000 })

  // Once they are there, the page says so
  says(service, 200, {
    status: 'success',
    data: { canister_id: website, registration_status: 'registered' },
  })
  answer(`MX ${DOMAIN}`, 200, hosts('mx1.gw', 'mx2.gw'))
  sends(true, 'ready')
  await expect(async () => {
    await section.getByRole('button', { name: 'Check again' }).click()
    await expect(domain).toContainText('Works', { timeout: 3_000 })
  }).toPass({ timeout: 60_000 })
  await expect(section).toContainText('Mail: Works')
  await expect(sending).toContainText('Sending: Works')
  // An advised record is still shown, though everything works
  await expect(section).toContainText('Every address works')
  await expect(section.getByRole('table')).toHaveCount(1)
  await expect(sending).toContainText('v=DMARC1; p=none')
  await context.close()
})
