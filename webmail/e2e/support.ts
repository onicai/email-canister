// The webmail in a real browser against real canisters on a local replica:
// what the spec files share, the test users, the backend and helpers.
// Run e2e/setup.sh first. Sign-in uses fixed keys, as the e2e build does;
// signin.spec.ts signs in through the local Internet Identity, and only a
// passkey sign-in on id.ai itself is checked by hand.

import { createHash } from 'node:crypto'
import { crc32, deflateSync } from 'node:zlib'
import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import path from 'node:path'
import {
  type Browser,
  type BrowserContext,
  expect,
  type Locator,
  type Page,
  type Request,
  type Response,
  type Route,
} from '@playwright/test'
import { Cbor } from '@icp-sdk/core/agent'
import { type Backend } from '../src/api'
import { asUser, identityOf } from './as_user'
import { env, icp } from './local'

export const DOMAIN = 'mail.example'
export const ADMIN = 'a1'.repeat(32)
export const USER_A = 'b2'.repeat(32)
export const USER_B = 'c3'.repeat(32)
// Members of the shared mailbox "team" only, so that it is the one they see
export const USER_C = 'd4'.repeat(32)
export const USER_D = 'e5'.repeat(32)
// The flags, as src/api.ts has them: importing that runs the page's own code
export const FLAG_SEEN = 1n
export const FLAG_FLAGGED = 2n
export const FOLDER_INBOX = 0n
export const FOLDER_TRASH = 1n
export const FOLDER_SPAM = 2n
// A 1x1 PNG, base64
export const PIXEL =
  'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNkYAAAAAYAAjCB0C8AAAAASUVORK5CYII='
export const principalOf = (seed: string) =>
  identityOf(seed).getPrincipal().toText()

export const backend = (method: string, arg = '()') =>
  icp('canister', 'call', 'email-canister-test', method, arg)
export const stub = (method: string, arg = '()') =>
  icp('canister', 'call', 'relay_stub', method, arg)

const candid = (s: string) =>
  `"${s.replace(/\\/g, '\\\\').replace(/"/g, '\\"').replace(/\r/g, '\\r').replace(/\n/g, '\\n')}"`

// The bytes, as the text of a Candid blob
export const candidBlob = (bytes: Uint8Array) =>
  Array.from(bytes, (b) => `\\${b.toString(16).padStart(2, '0')}`).join('')

let serial = 0

export type Mail = {
  subject: string
  body: Buffer | string
  contentType?: string
  from?: string
  envelopeUser?: string
  envelopeDomain?: string
  to?: string
  extraHeaders?: Record<string, string>
}

export function deliver(mail: Mail): void {
  serial += 1
  const headers: Record<string, string> = {
    'Message-ID': `<e2e-${serial}@sender.example>`,
    From: mail.from ?? 'Sender <sender@sender.example>',
    Date: 'Mon, 9 Nov 2026 12:00:00 +0100',
    Subject: mail.subject,
    'MIME-Version': '1.0',
    'Content-Type': mail.contentType ?? 'text/html; charset=utf-8',
    ...mail.extraHeaders,
  }
  const headerText = Object.entries(headers)
    .map(
      ([name, value]) =>
        `record { name = ${candid(name)}; value = ${candid(` ${value}\r\n`)} }`
    )
    .join('; ')
  const body = Buffer.from(mail.body)
  const blob = candidBlob(body)
  const argument =
    `(record { message_id = opt "gw"; gateway_flags = null; envelope = opt record { ` +
    `from = record { user = ${candid(mail.envelopeUser ?? 'sender')}; domain = ${candid(mail.envelopeDomain ?? 'sender.example')} }; ` +
    `to = vec { record { user = ${candid(mail.to ?? 'alice')}; domain = ${candid(DOMAIN)} } } }; ` +
    `message = opt record { headers = vec { ${headerText} }; body = blob "${blob}" } })`
  const file = path.join(mkdtempSync(path.join(tmpdir(), 'e2e-')), 'arg.did')
  writeFileSync(file, argument)
  const output = icp(
    'canister',
    'call',
    'email-canister-test',
    'smtp_request',
    '--args-file',
    file
  )
  expect(output).toMatch(/Ok/)
}

export function waitDrained(): Promise<void> {
  return expect
    .poll(() => /queued = (\d+)/.exec(backend('admin_ingest_stats'))?.[1], {
      timeout: 60_000,
    })
    .toBe('0')
}

export async function signedIn(
  browser: Browser,
  seed: string,
  options = {}
): Promise<{ context: BrowserContext; page: Page }> {
  const context = await browser.newContext(options)
  await context.addInitScript(
    (value) => window.sessionStorage.setItem('e2e-seed', value),
    seed
  )
  const page = await context.newPage()
  await page.goto(env.url)
  return { context, page }
}

export const sha256 = (data: Buffer | Uint8Array) =>
  createHash('sha256').update(data).digest('hex')

// The file a download saves, started by a click on the button `name`, or by
// `start`
export async function download(
  page: Page,
  start: RegExp | (() => Promise<unknown>)
): Promise<Buffer> {
  const [file] = await Promise.all([
    page.waitForEvent('download'),
    start instanceof RegExp
      ? page.getByRole('button', { name: start }).click()
      : start(),
  ])
  return readFileSync(await file.path())
}

// Whether a request is the page's call or query of `method`: the agent sends
// it as CBOR, in which the method name is plain text
export const callsTo = (request: Request, method: string) =>
  /\/api\/v\d\/canister\/[^/]+\/(call|query)$/.test(
    new URL(request.url()).pathname
  ) &&
  (request.postDataBuffer()?.includes(method) ?? false)

// The Candid argument of a request: the same for every try of one read, while
// its signed body changes when the expiry rounds to the next minute
export const argOf = (request: Request) =>
  Buffer.from(
    Cbor.decode<{ content: { arg: Uint8Array } }>(
      request.postDataBuffer() ?? Buffer.alloc(0)
    ).content.arg
  )

// Holds the page's requests for `method` until release(). With `late`, each is
// answered at once but its reply reaches the page only at release(), so it
// holds what was stored before. With `refuse`, they fail at release(). `seen`
// resolves at the first one, once it is answered when late.
export async function hold(
  page: Page,
  method: string,
  { late = false, refuse = false } = {}
): Promise<{ seen: Promise<void>; release: () => void }> {
  let release = () => {}
  const released = new Promise<void>((resolve) => (release = resolve))
  let reached = () => {}
  const seen = new Promise<void>((resolve) => (reached = resolve))
  await page.route('**/api/*/canister/*/*', async (route) => {
    if (!callsTo(route.request(), method)) return route.fallback()
    if (!late) {
      reached()
      await released
      return refuse ? route.abort() : route.continue()
    }
    // From the test, which cannot resolve the page's *.localhost name; the
    // path names the canister
    const url = new URL(route.request().url())
    url.hostname = '127.0.0.1'
    const response = await route.fetch({ url: url.toString() })
    reached()
    await released
    await route.fulfill({ response })
  })
  return { seen, release }
}

// Answers the page's reads of `method` as a replica that lags would: `back`
// takes a change back while the canister answers, and `again` makes it once
// more before the reply reaches the page
export async function stale(
  page: Page,
  method: string,
  back: () => Promise<unknown>,
  again: () => Promise<unknown>
): Promise<void> {
  await page.route('**/api/*/canister/*/*', async (route) => {
    if (!callsTo(route.request(), method)) return route.fallback()
    const url = new URL(route.request().url())
    url.hostname = '127.0.0.1'
    await back()
    let response
    try {
      response = await route.fetch({ url: url.toString() })
    } finally {
      // Also when the read failed, so the mailbox is left as it was
      await again()
    }
    await route.fulfill({ response })
  })
}

// The page's requests for `method`, as they are sent
export function watch(page: Page, method: string): Request[] {
  const seen: Request[] = []
  page.on('request', (request) => {
    if (callsTo(request, method)) seen.push(request)
  })
  return seen
}

// alice, called from the test itself
// One agent for every call: each fetches the root key
let aliceBackend: Promise<Backend> | undefined
export const asAlice = () =>
  (aliceBackend ??= asUser(USER_A, env.url, env.backend).catch((error) => {
    aliceBackend = undefined // the next call tries again
    throw error
  }))

// The newest of alice's sent messages with this subject, as the canister
// keeps it, or null while none is listed
export async function sentMessage(subject: string) {
  const alice = await asAlice()
  const { items } = await alice.mail_outbox_list('alice', {
    cursor: [],
    limit: 20n,
  })
  const sent = items.find((item) => item.subject === subject)
  return sent ? alice.mail_outbox_get('alice', sent.id) : null
}

// Opens Compose with a message to friend@example.org, for the test to add to
// and send
export async function compose(page: Page, subject: string): Promise<void> {
  await page.getByRole('button', { name: 'Compose' }).click()
  await page.getByLabel('To', { exact: true }).fill('friend@example.org')
  await page.getByLabel('Subject', { exact: true }).fill(subject)
}

export const send = (page: Page) =>
  page.getByRole('button', { name: 'Send', exact: true }).click()

// A download of alice's mailbox can start: none is under way
export async function noDownloadHeld(backend?: Backend): Promise<void> {
  const alice = backend ?? (await asAlice())
  const info = await alice.mail_export_freeze('alice', [])
  await alice.mail_export_thaw('alice', info.started_ns)
}

export const toastButton = (page: Page, name: string) =>
  page.getByTestId('toast').getByRole('button', { name }).click()

// After a send the folder shown stays: the note it leaves opens the Sent
// folder of the mailbox it went from
export const viewSent = (page: Page) => toastButton(page, 'View in Sent')

export const messageRow = (page: Page, text: string) =>
  page.locator('button.message', { hasText: text })

// A row's own action, which shows while the pointer is over the row. Hovered
// again where the list moved the row away: the retention line above it, which
// comes with a reply of its own, or a search that landed.
export async function rowAction(
  page: Page,
  text: string,
  action: string
): Promise<void> {
  const button = page.getByRole('button', { name: `${action}: ${text}` })
  await expect(async () => {
    await messageRow(page, text).hover({ timeout: 2_000 })
    await button.click({ timeout: 5_000 })
  }).toPass({ timeout: 30_000 })
}

// A finger's swipe across a row on a touch screen, through the browser's own
// touch events: `share` of the row's width, to the right when positive. Slow
// moves, so that only the distance decides; `hold` keeps the finger down,
// as for a picture of the swipe, until `lift`.
export async function swipeRow(
  page: Page,
  text: string,
  share: number,
  { hold = false } = {}
): Promise<() => Promise<void>> {
  const box = await page
    .locator('li.message-row', { hasText: text })
    .boundingBox()
  if (!box) throw new Error(`no row ${text}`)
  const cdp = await page.context().newCDPSession(page)
  const y = box.y + box.height / 2
  const start = share > 0 ? box.x + 40 : box.x + box.width - 40
  const touch = (type: 'touchStart' | 'touchMove' | 'touchEnd', x: number) =>
    cdp.send('Input.dispatchTouchEvent', {
      type,
      touchPoints: type === 'touchEnd' ? [] : [{ x, y }],
    })
  const lift = async () => {
    await touch('touchEnd', 0)
    await cdp.detach()
  }
  await touch('touchStart', start)
  try {
    const steps = 12
    for (let step = 1; step <= steps; step++) {
      await touch('touchMove', start + (share * box.width * step) / steps)
      await page.waitForTimeout(50)
    }
  } catch (e) {
    await lift()
    throw e
  }
  if (!hold) await lift()
  return lift
}

// The box that ticks a row
export const rowBox = (page: Page, text: string) =>
  page.locator('li.message-row', { hasText: text }).getByRole('checkbox')

// The open mailbox in the navigation shown, or in `scope`, such as the ☰
// drawer: a dropdown of the person's mailboxes
export const mailboxMenu = (scope: Page | Locator) =>
  scope.locator('details.mailboxes')

export const openMailboxMenu = (scope: Page | Locator) =>
  mailboxMenu(scope).locator('summary').click()

// A mailbox's button in the open dropdown
export const mailboxButton = (
  page: Page,
  local: string,
  scope: Page | Locator = page
) =>
  scope
    .getByRole('list', { name: 'Mailboxes' })
    .getByRole('button', { name: new RegExp(`^${local}`) })

// Opens the dropdown and chooses a mailbox, which closes it
export async function chooseMailbox(
  page: Page,
  local: string,
  scope: Page | Locator = page
): Promise<void> {
  await openMailboxMenu(scope)
  await mailboxButton(page, local, scope).click()
}

// A ⋮ menu, by the label of its button: List actions in a list's bar, More
// actions in the reader
export const menu = (page: Page, label: string) =>
  page
    .locator('details.menu')
    .filter({ has: page.getByLabel(label, { exact: true }) })

export const openMenu = (page: Page, label: string) =>
  page.getByLabel(label, { exact: true }).click()

// Opens a ⋮ menu and chooses one of its items, which closes it
export async function menuItem(
  page: Page,
  label: string,
  name: string
): Promise<void> {
  await openMenu(page, label)
  await menu(page, label).getByRole('button', { name, exact: true }).click()
}

// The navigation beside the page, as it is wider than a phone unless folded:
// the mailboxes, their folders and pages, and the account's own
export const nav = (page: Page) =>
  page.getByRole('navigation', { name: 'Navigation' })

// The first member of the Admin panel's new mailbox, by their User ID
export async function firstMemberById(page: Page, id: string): Promise<void> {
  await page.getByLabel('First member').selectOption('other')
  await page.getByLabel('User ID').fill(id)
}

// Folded by ☰, the rail of the folders' icons in its place
export const rail = (page: Page) =>
  page.getByRole('navigation', { name: 'Folders' })

// One of its buttons
export const navButton = (page: Page, name: string) =>
  nav(page).getByRole('button', { name, exact: true })

export const navItem = (page: Page, name: string) =>
  navButton(page, name).click()

// The account at the foot of the navigation, beside the page, in its rail or
// in the ☰ drawer, whose menu opens upward: the address, the usage, Export
// mailbox…, the release, and Sign out
export const account = (scope: Page | Locator) =>
  scope.locator('details.account')
export const accountSummary = (scope: Page | Locator) =>
  account(scope).locator('summary')
// Found while the menu is closed too, so that its state can be read without
// opening it
export const accountButton = (scope: Page | Locator, name: string) =>
  account(scope).getByRole('button', { name, exact: true, includeHidden: true })

// Opens the account's menu and chooses one of its buttons, which closes it
export async function accountItem(
  scope: Page | Locator,
  name: string
): Promise<void> {
  await accountSummary(scope).click()
  await accountButton(scope, name).click()
}

export const signOut = (page: Page) => accountItem(page, 'Sign out')

// The account's export of the mailbox shown, and the dialog it asks in
export const EXPORT = 'Export mailbox…'
export const exportDialog = (page: Page) =>
  page.getByRole('dialog', { name: 'Export mailbox' })

// A download of the mailbox shown, started from the account and its dialog
export async function downloadCopy(page: Page): Promise<void> {
  await accountItem(page, EXPORT)
  await exportDialog(page)
    .getByRole('button', { name: 'Download', exact: true })
    .click()
}

// The bar along the top
export const appBar = (page: Page) => page.locator('.appbar')

// At phone width: the screen's size, the ☰ drawer, the bar's 🔍 search, and
// selection mode
export const PHONE = { width: 390, height: 844 }

export const signedInPhone = (browser: Browser, seed: string, options = {}) =>
  signedIn(browser, seed, { viewport: PHONE, ...options })

export const drawer = (page: Page) =>
  page.getByRole('dialog', { name: 'Navigation' })

export const drawerButton = (page: Page, name: string) =>
  drawer(page).getByRole('button', { name, exact: true })

export async function openDrawer(page: Page): Promise<void> {
  await page.getByRole('button', { name: 'Menu', exact: true }).click()
  await expect(drawer(page)).toBeVisible()
}

// Opens the drawer and chooses one of its buttons, which closes it
export async function drawerItem(page: Page, name: string): Promise<void> {
  await openDrawer(page)
  await drawerButton(page, name).click()
  await expect(drawer(page)).toHaveCount(0)
}

// Opens the field, unless a search has it open already
export async function phoneSearch(page: Page, text: string): Promise<void> {
  const field = page.getByRole('textbox', { name: 'Search mail' })
  if (!(await field.isVisible())) {
    await appBar(page)
      .getByRole('button', { name: 'Search', exact: true })
      .click()
  }
  await searchIn(field, text)
}

export async function phoneOpenMail(page: Page, text: string): Promise<void> {
  await drawerItem(page, 'Inbox')
  await phoneSearch(page, text)
  await openFound(page, text)
}

// The list's Refresh, in the bar along the top
export const refreshList = (page: Page) =>
  appBar(page).getByRole('button', { name: 'Refresh', exact: true }).click()

// A list's ⋮ item Select all, at a wider width with none ticked; once
// messages are ticked, the selection bar's ⋮ has it
export const selectAll = (page: Page) =>
  menuItem(page, 'List actions', 'Select all')

export const stopSelecting = (page: Page) =>
  page.getByRole('button', { name: 'Stop selecting', exact: true }).click()

// What a download shows while it runs, below the bar. Gone once it has
// ended, its thaw included: the navigation's button is enabled again then.
export const downloadStatus = (page: Page) =>
  page.locator('.notices').getByRole('status')

async function searchIn(field: Locator, text: string): Promise<void> {
  await field.fill(text)
  await field.press('Enter')
}

export const search = (page: Page, text: string) =>
  searchIn(page.getByLabel('Search mail'), text)

// Searches for `text`, and waits until the list shows the `count` rows that
// hold `shown` and no other. Until the search's reply lands the list still
// shows the folder's mail, whose rows can hold `shown` too: Select all would
// then tick the whole folder.
export async function searchShows(
  page: Page,
  text: string,
  shown: string,
  count: number
): Promise<void> {
  await search(page, text)
  await expect(messageRow(page, shown)).toHaveCount(count)
  await expect(page.locator('button.message')).toHaveCount(count)
}

// By its text: until the search returns, the list still shows earlier mail
const openFound = (page: Page, text: string) =>
  messageRow(page, text).first().click()

export async function openMail(page: Page, text: string): Promise<void> {
  await folder(page, 'Inbox')
  await search(page, text)
  await openFound(page, text)
}

// The colour a brand role resolves to on the page, as the browser reports it
export function roleColour(page: Page, role: string): Promise<string> {
  return page.evaluate((name) => {
    const probe = document.createElement('div')
    probe.style.color = `var(${name})`
    document.body.append(probe)
    const colour = getComputedStyle(probe).color
    probe.remove()
    return colour
  }, role)
}

export const bodyOf = (page: Page) =>
  page.frameLocator('iframe.body').locator('body')

// Makes the users members of the mailbox `local`, created by the first test
// that needs it
export function joinMailbox(local: string, ...seeds: string[]): void {
  if (!backend('admin_list_entries').includes(`local = "${local}"`)) {
    backend(
      'admin_create_mailbox',
      `(record { local = "${local}"; quota_bytes = null; first_member = null })`
    )
  }
  for (const seed of seeds) {
    try {
      backend(
        'admin_add_member',
        `("${local}", principal "${principalOf(seed)}", null)`
      )
    } catch (e) {
      if (!String(e).includes('already a member')) throw e
    }
  }
}

export const joinTeam = (...seeds: string[]) => joinMailbox('team', ...seeds)

// The uid of the message in `local` that `query` finds, once delivered
export async function uidOf(
  user: Awaited<ReturnType<typeof asUser>>,
  local: string,
  query: string
): Promise<bigint> {
  let uid = 0n
  await expect
    .poll(async () => {
      const { items } = await user.mail_search(local, {
        query,
        folder: 0n,
        cursor: [],
        limit: 1n,
      })
      uid = items[0]?.uid ?? 0n
      return uid
    })
    .not.toBe(0n)
  return uid
}

// Sets a message's arrival (received_ns), or when it left the Inbox
// (folder_ns), `days` earlier
export const backdate = (
  local: string,
  uid: bigint,
  column: 'received_ns' | 'folder_ns',
  days: number
) =>
  backend(
    'dev_file_exec',
    `("${local}", "UPDATE messages SET ${column} = ${column} - ` +
      `${BigInt(days) * 86_400_000_000_000n} WHERE uid = ${uid}")`
  )

// Ends the page's sign-in, as an expiry would
export const endSignIn = (page: Page) =>
  page.evaluate(() => {
    window.sessionStorage.removeItem('e2e-seed')
    window.dispatchEvent(new Event('e2e-session-end'))
  })

export async function signInAgain(page: Page, seed: string): Promise<void> {
  await page.evaluate(
    (value) => window.sessionStorage.setItem('e2e-seed', value),
    seed
  )
  await page
    .getByRole('button', { name: 'Sign in with Internet Identity' })
    .click()
}

// Answers the page's dialogs in turn: text for a prompt, true or false for a
// confirm. Returns the messages they showed.
export function answer(page: Page, ...answers: (string | boolean)[]): string[] {
  const shown: string[] = []
  page.on('dialog', async (dialog) => {
    shown.push(dialog.message())
    const next = answers.shift()
    if (next === false || next === undefined) await dialog.dismiss()
    else await dialog.accept(next === true ? undefined : next)
  })
  return shown
}

export const undo = (page: Page) => toastButton(page, 'Undo')

// A folder or page of the mailbox shown, from the navigation
export const folder = navItem

export const reader = (page: Page) => page.locator('article.reader')

// Waits until the open message is measured and its own frame has loaded its
// document, not the blank one it starts with. In CI, a confirm opened while the
// reader's frames still loaded was closed before the test could answer it.
export async function bodyShown(page: Page): Promise<void> {
  await expect(reader(page).locator('iframe.body')).toHaveAttribute(
    'data-fit',
    /./
  )
  await expect
    .poll(() =>
      bodyOf(page).evaluate(
        (body) =>
          body.ownerDocument.readyState === 'complete' &&
          body.ownerDocument.querySelector('meta[name="referrer"]') !== null
      )
    )
    .toBe(true)
}

// The open message to Spam, once it has loaded: Reply waits for that
export async function spamFromReader(page: Page): Promise<void> {
  await expect(
    reader(page).getByRole('button', { name: 'Reply' })
  ).toBeEnabled()
  await reader(page).getByRole('button', { name: 'Spam', exact: true }).click()
}

// Each spec file gets a backend of its own: reinstalled, so no file sees what
// another left, and configured as the deployment would be. alice and bob are
// onboarded too, unless the file onboards them itself. The relay stub starts
// over as well, once the old backend can send it nothing more.
export function freshBackend({
  onboard = true,
  settings = [] as string[], // of the installation
} = {}): void {
  icp(
    'deploy',
    'email-canister-test',
    '--mode',
    'reinstall',
    '--yes',
    ...settings
  )
  stub('stub_reset')
  icp(
    'canister',
    'settings',
    'update',
    'email-canister-test',
    '--add-controller',
    principalOf(ADMIN)
  )
  backend('admin_set_domain', `("${DOMAIN}")`)
  backend('admin_set_bridge', `(principal "${env.stub}")`)
  backend(
    'dev_outbox_timing',
    '(1_000_000_000 : nat64, 600_000_000_000 : nat64, 86_400_000_000_000 : nat64)'
  )
  if (onboard) {
    joinMailbox('alice', USER_A)
    joinMailbox('bob', USER_B)
  }
}

type Rgb = [number, number, number]

// A PNG made here, as a photo from the person's device: of the colour
// given, or the one it gives for each pixel
export function png(
  width: number,
  height: number,
  colour: Rgb | ((x: number, y: number) => Rgb)
) {
  const of = typeof colour === 'function' ? colour : () => colour
  const chunk = (type: string, data: Buffer) => {
    const length = Buffer.alloc(4)
    length.writeUInt32BE(data.length)
    const body = Buffer.concat([Buffer.from(type, 'latin1'), data])
    const crc = Buffer.alloc(4)
    crc.writeUInt32BE(crc32(body))
    return Buffer.concat([length, body, crc])
  }
  const header = Buffer.alloc(13)
  header.writeUInt32BE(width, 0)
  header.writeUInt32BE(height, 4)
  header.set([8, 2, 0, 0, 0], 8) // 8 bits, RGB
  const row = (y: number) =>
    Buffer.concat([
      Buffer.from([0]),
      Buffer.alloc(width * 3).map((_, i) => of(Math.floor(i / 3), y)[i % 3]),
    ])
  const rows = Array.from({ length: height }, (_, y) => row(y))
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', header),
    chunk('IDAT', deflateSync(Buffer.concat(rows))),
    chunk('IEND', Buffer.alloc(0)),
  ])
}

// The banner for a newer webmail on the server (src/Update.tsx), and what its
// check reads: the server's page
export const updateBanner = (page: Page) =>
  page.getByRole('status').filter({ hasText: 'newer version' })
export const asksForNewer = (r: Response) =>
  new URL(r.url()).pathname === '/' && r.request().resourceType() === 'fetch'

// The page comes back into view, where it asks
export async function backInView(page: Page): Promise<void> {
  const asked = page.waitForResponse(asksForNewer)
  await page.evaluate(() =>
    document.dispatchEvent(new Event('visibilitychange'))
  )
  await asked
}

// The server's page names another script, as after a deploy
export async function newerPage(route: Route): Promise<void> {
  const response = await route.fetch()
  const body = (await response.text()).replace(
    /\/assets\/index-[^"]+\.js/,
    '/assets/index-newer.js'
  )
  await route.fulfill({ response, body })
}
export const serveNewer = (page: Page) =>
  page.route(
    (url) => url.pathname === '/',
    (route) =>
      route.request().resourceType() === 'fetch'
        ? newerPage(route)
        : route.fallback()
  )
