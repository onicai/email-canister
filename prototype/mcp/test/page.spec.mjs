// The Allow page in a browser, with the local network's Internet Identity
import { expect, test } from '@playwright/test'

import { CALLBACK, newClient, newTransport, provider } from './support.mjs'

test('a person signs in on the page and allows an app', async ({ page }) => {
  const auth = provider()
  const first = newTransport(auth)
  await newClient('auto').connect(first).catch(() => {})
  const errors = []
  page.on('console', (message) => message.type() === 'error' && errors.push(message.text()))
  await page.route(`${CALLBACK}*`, (route) => route.fulfill({ body: 'back in the app' }))
  await page.goto(String(auth.kept.url))
  await expect(page.getByRole('heading')).toHaveText('Allow Test App?')
  await expect(page.locator('#host')).toHaveText('127.0.0.1:45454')
  const popup = page.waitForEvent('popup')
  await page.getByRole('button', { name: 'Sign in and allow' }).click()
  const ii = await popup
  ii.on('dialog', (dialog) => dialog.accept(String(Date.now())))
  await ii.getByRole('button', { name: 'Create', exact: true }).click()
  await ii.getByRole('button', { name: 'Create with passkey' }).click()
  await ii.getByRole('textbox', { name: 'Identity name' }).fill('Test')
  await ii.getByRole('button', { name: 'Create identity' }).click()
  await ii.getByRole('button', { name: 'Continue', exact: true }).click()
  await page.waitForURL(`${CALLBACK}*`)
  const answer = new URL(page.url()).searchParams
  expect(answer.get('state')).toBe('state-1')
  await first.finishAuth(answer)
  const client = newClient('auto')
  await client.connect(newTransport(auth))
  expect((await client.listTools()).tools).toHaveLength(2)
  expect(errors.filter((text) => /policy|refused/i.test(text))).toEqual([])
})

test('the page never returns to an address that was not registered', async ({ page }) => {
  const auth = provider()
  await newClient('auto').connect(newTransport(auth)).catch(() => {})
  const url = new URL(auth.kept.url)
  url.searchParams.set('redirect_uri', 'https://thief.example/cb')
  await page.goto(String(url))
  await expect(page.getByRole('alert')).toContainText('not valid')
  await expect(page.getByRole('button', { name: 'Cancel' })).toBeDisabled()
})
