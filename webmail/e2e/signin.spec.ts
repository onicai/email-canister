// The real sign-in, through the Internet Identity that a local network with
// `ii: true` serves at id.ai.localhost, on the normal webmail build. The other
// specs use the e2e build, whose fixed keys skip all of this.

import { expect, test, type Page } from '@playwright/test'
import { env, icp } from './local'

async function openSignIn(page: Page, url = env.real_url): Promise<Page> {
  await page.goto(url)
  const popup = page.waitForEvent('popup')
  await page
    .getByRole('button', { name: 'Sign in with Internet Identity' })
    .click()
  return popup
}

// The screens of the Internet Identity that icp's network launcher serves, the
// latest one when CI's cache has none. The local Internet Identity asks for a
// seed index in place of a passkey, answered after `wait` ms.
async function createIdentity(ii: Page, wait = 0) {
  // An index can create only one identity on a network, so each run takes
  // its own.
  const seed = String(Date.now())
  ii.on('dialog', async (dialog) => {
    await new Promise((resolve) => setTimeout(resolve, wait))
    await dialog.accept(seed)
  })
  await ii.getByRole('button', { name: 'Create', exact: true }).click()
  await ii.getByRole('button', { name: 'Create with passkey' }).click()
  await ii.getByRole('textbox', { name: 'Identity name' }).fill('Test')
  await ii.getByRole('button', { name: 'Create identity' }).click()
  await ii.getByRole('button', { name: 'Continue', exact: true }).click()
}

const signInAlert = (page: Page) => page.getByRole('alert')

test('a user signs in through the local Internet Identity', async ({
  page,
}) => {
  // The features the page opens Internet Identity with
  await page.addInitScript(() => {
    const open = window.open.bind(window)
    window.open = (url, target, features) => {
      sessionStorage.setItem('opened-with', features ?? '')
      return open(url, target, features)
    }
  })
  const ii = await openSignIn(page)
  // A popup window, which a size in the features asks for, so this page stays
  // visible: a page in a hidden tab gets its timers slowed, and the sign-in's
  // heartbeat then times out
  expect(
    await page.evaluate(() => sessionStorage.getItem('opened-with'))
  ).toMatch(/\bwidth=\d+\b.*\bheight=\d+\b/)
  await createIdentity(ii)

  // The backend answered a call signed with the delegation, which needs the
  // local network's root key
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  const principal = (await page.getByTestId('principal').textContent()) ?? ''
  expect(principal).toMatch(/^[a-z0-9-]{20,}$/)

  // A controller of the backend gets the Admin panel
  icp(
    'canister',
    'settings',
    'update',
    'email-canister-test',
    '--add-controller',
    principal
  )
  let removal: unknown
  try {
    await page.reload()
    // In the navigation, not a person's Make admin
    await expect(
      page.getByRole('button', { name: 'Admin', exact: true })
    ).toBeVisible()
  } finally {
    try {
      icp(
        'canister',
        'settings',
        'update',
        'email-canister-test',
        '--remove-controller',
        principal
      )
    } catch (error) {
      console.error(`${principal} is still a controller:`, error)
      removal = error
    }
  }
  // Reached only when the test passed, so a failed test keeps its own error
  if (removal !== undefined) throw removal
})

test('a user signs in on the webmail that is one wasm', async ({ page }) => {
  // The content policy of its headers refused nothing
  const errors: string[] = []
  page.on('console', (message) => {
    if (message.type() === 'error') errors.push(message.text())
  })
  await page.goto(env.wasm_url)
  await expect(page.getByRole('img', { name: 'email-canister' })).toBeVisible()
  await createIdentity(await openSignIn(page, env.wasm_url))
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  await expect(page).toHaveTitle(/email-canister/)
  await page.reload()
  await expect(page.getByTestId('principal')).toBeVisible()
  expect(errors.filter((text) => /policy|refused/i.test(text))).toEqual([])
})

// The prompt blocks the pop-up's page while it is open, so that page answers
// no heartbeat; the library gives up after 10 seconds without one
test('a user who answers the prompt after 5 seconds signs in', async ({
  page,
}) => {
  await createIdentity(await openSignIn(page), 5_000)
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
})

// A page in Internet Identity's place: it answers the heartbeat, and a sign-in
// with `error`, or never without one
const standIn = (page: Page, error?: string) =>
  page.context().route('**/authorize*', (route) =>
    route.fulfill({
      contentType: 'text/html',
      body: `<script>
        const error = ${JSON.stringify(error ?? null)}
        addEventListener('message', ({ data, source, origin }) => {
          const reply = (answer) =>
            source.postMessage({ jsonrpc: '2.0', id: data.id, ...answer }, origin)
          if (data.method === 'icrc29_status') {
            reply({ result: 'ready' })
            return
          }
          document.title = 'asked'
          if (error) reply({ error: { code: 1000, message: error } })
        })
      </script>`,
    })
  )

test('a sign-in window closed early says so, and to try again', async ({
  page,
}) => {
  await standIn(page)
  const ii = await openSignIn(page)
  await expect(ii).toHaveTitle('asked')
  await ii.close()
  await expect(signInAlert(page)).toHaveText(
    'Sign-in was closed before it finished. Try again.'
  )
})

test('a sign-in window closed as it first answers says so, and to try again', async ({
  page,
}) => {
  await standIn(page)
  // Before the library hears that answer, and sends the sign-in
  await page.addInitScript(() => {
    const open = window.open.bind(window)
    window.open = (url, target, features) => {
      const opened = open(url, target, features)
      addEventListener('message', () => opened?.close())
      return opened
    }
  })
  await openSignIn(page)
  await expect(signInAlert(page)).toHaveText(
    'Sign-in was closed before it finished. Try again.'
  )
})

test('a sign-in window that never answered says to check the connection', async ({
  page,
}) => {
  await page
    .context()
    .route('**/authorize*', (route) =>
      route.fulfill({ contentType: 'text/html', body: 'no answer' })
    )
  const ii = await openSignIn(page)
  await expect(ii.getByText('no answer')).toBeVisible()
  await ii.close()
  await expect(signInAlert(page)).toHaveText(
    'The sign-in window closed before Internet Identity answered. Try again, and check your connection if it keeps happening.'
  )
})

test('a blocked sign-in window says to allow pop-ups', async ({ page }) => {
  await page.addInitScript(() => {
    window.open = () => null
  })
  await page.goto(env.real_url)
  await page
    .getByRole('button', { name: 'Sign in with Internet Identity' })
    .click()
  await expect(signInAlert(page)).toHaveText(
    'Your browser blocked the sign-in window. Allow pop-ups for this page, then try again.'
  )
})

test('an error of Internet Identity shows with what to do about it', async ({
  page,
}) => {
  await standIn(page, 'No such origin')
  await openSignIn(page)
  await expect(signInAlert(page)).toHaveText(
    'Sign-in did not finish. Try again. If it keeps failing, send your administrator this: No such origin'
  )
})

// Signs in, then out, and returns the texts the page showed from the click on
// Sign out until the sign-in page stayed: the message this looks for was there
// for a moment only
async function signOutWatched(page: Page) {
  await createIdentity(await openSignIn(page))
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  return async (settled: () => Promise<void>) => {
    await page.evaluate(() => {
      const shown: string[] = []
      Object.assign(window, { shown })
      new MutationObserver(() => shown.push(document.body.innerText)).observe(
        document.body,
        { childList: true, subtree: true, characterData: true }
      )
    })
    await page.getByRole('button', { name: 'Sign out' }).click()
    await expect(
      page.getByRole('button', { name: 'Sign in with Internet Identity' })
    ).toBeVisible()
    await settled()
    return page.evaluate(() =>
      (window as unknown as { shown: string[] }).shown.join('\n')
    )
  }
}

test('a sign-out does not say that the sign-in has ended', async ({ page }) => {
  const signOut = await signOutWatched(page)
  // The call that ends the sign-in at Internet Identity
  const ended = page.waitForResponse(/\/api\/.*\/call$/)
  const shown = await signOut(async () => {
    await (await ended).finished()
    // Time for a failure after it to show
    await page.waitForTimeout(2_000)
  })
  expect(shown).toContain(await page.locator('h1').innerText())
  expect(shown).not.toContain('Your sign-in has ended')
  await expect(signInAlert(page)).toHaveCount(0)
})

test('a sign-out that cannot reach Internet Identity says so', async ({
  page,
}) => {
  const signOut = await signOutWatched(page)
  await page.route('**/api/**', (route) => route.abort())
  const shown = await signOut(() =>
    expect(signInAlert(page)).toHaveText(
      'You are signed out in this browser, but the sign-in could not be ended at Internet Identity. It ends by itself within 7 days.'
    )
  )
  expect(shown).not.toContain('Your sign-in has ended')
  // Signed out in this browser
  await page.unroute('**/api/**')
  await page.reload()
  await expect(
    page.getByRole('button', { name: 'Sign in with Internet Identity' })
  ).toBeVisible()
})
