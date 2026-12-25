// An admin changes the look of the webmail as one wasm. The page they do it on
// is the e2e build, whose own look stays; the change shows at the wasm's
// address.

import { writeFileSync } from 'node:fs'
import { expect, test } from '@playwright/test'
import {
  changed,
  contrast,
  decodeLook,
  encodeLook,
  mainColourOf,
  type Look,
} from '../src/look'
import { env, icp } from './local'
import {
  ADMIN,
  answer,
  backend,
  candidBlob,
  DOMAIN,
  folder,
  freshBackend,
  PIXEL,
  principalOf,
  signedIn,
  USER_A,
} from './support'

test.describe.configure({ mode: 'serial' })

const fresh = () =>
  icp(
    ...['deploy', 'webmail-wasm', '--mode', 'reinstall', '--yes'],
    ...['--args-file', 'build/webmail-settings.did']
  )

test.beforeAll(() => {
  fresh()
  const id = icp('canister', 'status', 'webmail-wasm', '--id-only').trim()
  const unused = candidBlob(new Uint8Array(32)) // no code has this hash
  freshBackend({
    settings: [
      '--args',
      `(record { domain = "${DOMAIN}"; claim_hash = blob "${unused}"; webmail = opt principal "${id}" })`,
    ],
  })
})
// The other tests expect the look that the setup gave it
test.afterAll(fresh)

test('an admin changes the names, the main colour and the logo', async ({
  browser,
  request,
}) => {
  const served = async (path: string) => {
    const answer = await request.get(`${env.wasm_url}/${path}`)
    expect(answer.status(), path).toBe(200)
    return answer
  }
  const brand = async () => (await (await served('settings.json')).json()).brand
  const before = await brand()

  const { context, page } = await signedIn(browser, ADMIN)
  const look = page.getByRole('region', { name: 'Look' })
  const save = look.getByRole('button', { name: 'Save the look' })
  const name = look.getByLabel('Name', { exact: true })
  await expect(name).toHaveValue(before.label, { timeout: 30_000 })
  await name.fill('Post')
  await look.getByLabel('Main colour').fill('#0055aa')

  const logo = look.getByLabel('Logo', { exact: true })
  const text = { name: 'a.txt', mimeType: 'text/plain', buffer: Buffer.of(1) }
  await logo.setInputFiles(text)
  await expect(look.getByRole('alert')).toContainText('SVG, PNG, JPEG or WebP')
  const buffer = Buffer.from(PIXEL, 'base64')
  await logo.setInputFiles({ name: 'x.png', mimeType: 'image/png', buffer })
  await expect(look.getByRole('alert')).toHaveCount(0)
  // The page's Content-Security-Policy lets it show
  const preview = look.getByRole('img', { name: 'The logo' })
  await expect
    .poll(() => preview.evaluate((img: HTMLImageElement) => img.naturalWidth))
    .toBe(1)
  const loaded = page.waitForEvent('load')
  await save.click()

  await expect
    .poll(async () => (await brand()).label, { timeout: 30_000 })
    .toBe('Post')
  const after = await brand()
  expect(after.logo.light).toContain('/brand/logo.png')
  const file = await served(after.logo.light.slice(1))
  expect((await file.body()).equals(buffer)).toBe(true)
  expect(await (await served('brand.css')).text()).toContain(
    '--action: #0055aa;'
  )
  // The rest is as it was
  expect({ ...after, label: before.label, logo: before.logo }).toEqual(before)

  // The page has loaded again, and has what is saved now
  await loaded
  await expect(name).toHaveValue('Post', { timeout: 30_000 })
  await look.getByRole('button', { name: 'Remove the logo' }).click()
  await save.click()
  await expect
    .poll(async () => (await brand()).logo, { timeout: 30_000 })
    .toBeNull()
  await context.close()
})

test('a change can be taken back without loading the page again', async ({
  browser,
  request,
}, testInfo) => {
  backend('admin_add_admin', `(principal "${principalOf(USER_A)}")`)
  const { context, page } = await signedIn(browser, USER_A)
  // A message being written, for which the page asks before it loads again
  await page.getByRole('button', { name: 'Compose' }).click()
  await page
    .getByRole('dialog', { name: 'New message' })
    .getByLabel('Subject')
    .fill('Unsent')
  await folder(page, 'Admin')
  const look = page.getByRole('region', { name: 'Look' })
  const name = look.getByLabel('Name', { exact: true })
  await expect(name).not.toHaveValue('', { timeout: 30_000 })
  const before = await name.inputValue()
  const asked = answer(page, false, false)
  const brand = async () =>
    (await (await request.get(`${env.wasm_url}/settings.json`)).json()).brand
  const { tagline } = await brand()
  expect(tagline).not.toBe('')
  // A controller changes something that this page still shows as it was
  const told = icp('canister', 'call', 'webmail-wasm', 'look', '()')
  const file = testInfo.outputPath('look.did')
  writeFileSync(file, told.replace(tagline, 'From a controller'))
  icp('canister', 'call', 'webmail-wasm', 'set_look', '--args-file', file)
  for (const value of ['Another', before]) {
    await name.fill(value)
    // Not the button, which the message's window can cover
    await name.press('Enter')
    await expect
      .poll(async () => (await brand()).label, { timeout: 30_000 })
      .toBe(value)
    await expect(look.getByRole('status')).toContainText('Saved')
  }
  expect((await brand()).tagline).toBe('From a controller')
  expect(asked).toHaveLength(2)
  await context.close()
})

test('the page shows the look there is, and holds still while it saves', async ({
  browser,
}, testInfo) => {
  const lookNow = () => {
    const [, bytes] = /blob "([^"]*)"/.exec(backend('admin_look')) ?? []
    return decodeLook(Buffer.from(bytes.replaceAll('\\', ''), 'hex'))
  }
  const give = (look: Look) => {
    const file = testInfo.outputPath('give.did')
    writeFileSync(file, `(blob "${candidBlob(encodeLook(look))}")`)
    icp(
      ...['canister', 'call', 'email-canister-test', 'admin_set_look'],
      ...['--args-file', file]
    )
  }
  const content = Buffer.from(PIXEL, 'base64')
  const logo = { type: 'image/png', content }
  give(changed({ ...lookNow(), tagline: ' Spaced ' }, { logo }))

  const { context, page } = await signedIn(browser, ADMIN)
  const look = page.getByRole('region', { name: 'Look' })
  const tagline = look.getByLabel('Line below it, before signing in')
  await expect(tagline).toHaveValue(' Spaced ', { timeout: 30_000 })
  // Not the logo that the page itself was loaded with
  const preview = look.getByRole('img', { name: 'The logo' })
  await expect
    .poll(() => preview.evaluate((img: HTMLImageElement) => img.naturalWidth))
    .toBe(1)

  // Somebody else changes the line, which this page did not touch
  give({ ...lookNow(), tagline: 'Newer' })
  let holding = true
  const held: (() => Promise<void>)[] = []
  await page.route('**/api/v*/canister/*/call', (route) => {
    if (!holding) return route.continue()
    held.push(() => route.continue())
  })
  await look.getByLabel('Main colour').fill('#0055aa')
  await look.getByRole('button', { name: 'Save the look' }).click()
  await expect.poll(() => held.length).toBeGreaterThan(0)
  await expect(tagline).toBeDisabled()
  holding = false
  const loaded = page.waitForEvent('load')
  for (const go of held) await go()
  await loaded
  await expect(tagline).toHaveValue('Newer', { timeout: 30_000 })
  await expect(look.getByLabel('Main colour')).toHaveValue('#0055aa')
  await page.unrouteAll({ behavior: 'ignoreErrors' })
  await context.close()
})

const plain: Look = {
  name: 'Mail',
  label: 'Mail',
  tagline: '',
  dark: true,
  roles: [
    { name: 'surface', light: '#ffffff', dark: '#161616' },
    { name: 'surface-raised', light: '#ffffff', dark: '#262626' },
    { name: 'selected', light: '#e6e6e6', dark: '#333333' },
    { name: 'action', light: '#262626', dark: '#e6e6e6' },
  ],
  families: [],
  fonts: [],
  logo: [],
  background: [],
  icons: [],
  apple_touch: [],
  files: [],
}

test('text stays readable with any main colour', () => {
  for (const colour of [
    ...['#000000', '#ffffff', '#ffff00', '#0000ff', '#ff0000'],
    ...['#777777', '#767676', '#00aa55', '#123456', '#fedcba'],
  ]) {
    const look = changed(plain, { colour })
    expect(mainColourOf(look)).toBe(colour)
    const role = (name: string) => {
      const found = look.roles.filter((r) => r.name === name)
      expect(found, name).toHaveLength(1)
      return found[0]
    }
    for (const theme of ['light', 'dark'] as const)
      for (const [text, behind] of [
        ['on-action', 'action'],
        ['on-action', 'action-hover'],
        ['action-text', 'surface'],
        ['action-text', 'surface-raised'],
        ['action-text', 'selected'],
      ])
        expect(
          contrast(role(text)[theme], role(behind)[theme]),
          `${colour}: ${text} on ${behind}, ${theme}`
        ).toBeGreaterThanOrEqual(4.5)
  }
  // On a colour that cannot be measured, it is black, or white in the dark
  const roles = [{ name: 'surface', light: 'oklch(1 0 0)', dark: 'black' }]
  const text = changed({ ...plain, roles }, { colour: '#ffff00' }).roles
  expect(text.find(({ name }) => name === 'action-text')).toEqual({
    name: 'action-text',
    light: '#000000',
    dark: '#ffffff',
  })
  // Without a new colour, those of each theme stay
  expect(changed(plain, { label: 'Post' })).toEqual({ ...plain, label: 'Post' })
})

test('a new logo leaves the files that something else shows', () => {
  const content = new Uint8Array([1])
  const look: Look = {
    ...plain,
    logo: [{ light: 'logo.png', dark: 'dark.png', alt: 'Old' }],
    icons: [{ file: 'logo.png', sizes: '' }],
    files: [
      { name: 'logo.png', content },
      { name: 'dark.png', content },
    ],
  }
  const type = 'image/png'
  const next = changed(look, { logo: { type, content } })
  expect(next.logo).toEqual([
    { light: 'logo-2.png', dark: 'logo-2.png', alt: '' },
  ])
  expect(next.files.map((file) => file.name)).toEqual([
    'logo.png',
    'logo-2.png',
  ])
  expect(changed(look, { logo: null }).files).toHaveLength(1)
  expect(changed(look, {}).files).toBe(look.files)
})
