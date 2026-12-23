// The webmail tests of the Admin panel.
// Each spec file runs on a backend of its own (freshBackend in support.ts).

import { expect, type Locator, type Page, test } from '@playwright/test'
import { errorText } from '../src/api'
import { asUser } from './as_user'
import { env } from './local'
import {
  ADMIN,
  answer,
  asAlice,
  backend,
  callsTo,
  deliver,
  DOMAIN,
  firstMemberById,
  freshBackend,
  hold,
  navButton,
  openMail,
  PHONE,
  principalOf,
  signedIn,
  USER_A,
  USER_B,
  USER_C,
  waitDrained,
  watch,
} from './support'

test.describe.configure({ mode: 'serial' })

test.beforeAll(() => freshBackend())

const memberDialog = (page: Page) => page.getByRole('dialog')

const giveAccess = (page: Page) =>
  memberDialog(page).getByRole('button', { name: 'Give access' }).click()

// Adds a member by their User ID in the mailbox row's dialog; the test
// answers the confirm
async function addMemberById(page: Page, row: Locator, id: string) {
  await row.getByRole('button', { name: 'Add member' }).click()
  await memberDialog(page).getByLabel('Person').selectOption('other')
  await memberDialog(page).getByLabel('User ID').fill(id)
  await giveAccess(page)
}

test('the Admin panel retries mail that could not be moved', async ({
  browser,
}) => {
  backend('dev_trap_moves', '(true)')
  try {
    deliver({ subject: 'Stuck quokka', body: '<p>A quokka.</p>', to: 'bob' })
    await waitDrained()
  } finally {
    backend('dev_trap_moves', '(false)')
  }
  const admin = await signedIn(browser, ADMIN)
  await expect(admin.page.getByTestId('totals')).toContainText(
    'Quarantined in the queue1'
  )
  await admin.page
    .getByTestId('entry-bob')
    .getByRole('button', { name: 'Retry stuck mail' })
    .click()
  await expect(admin.page.getByTestId('notice')).toHaveText(
    'Queued 1 stuck message for bob again.'
  )
  await waitDrained()
  await admin.context.close()

  const { context, page } = await signedIn(browser, USER_B)
  await openMail(page, 'quokka')
  await expect(page.getByTestId('subject')).toHaveText('Stuck quokka')
  await context.close()
})

test('the Admin panel checks a mailbox and shows one held for repair', async ({
  browser,
}) => {
  const admin = await signedIn(browser, ADMIN)
  const bob = admin.page.getByTestId('entry-bob')
  const checkBob = () => bob.getByRole('button', { name: 'Check' }).click()
  await checkBob()
  await expect(admin.page.getByTestId('notice')).toHaveText(
    'bob: the mailbox is sound.'
  )

  const counters = (change: string) =>
    backend(
      'dev_file_exec',
      `("bob", "UPDATE counters SET next_uid = next_uid ${change}")`
    )
  counters('+ 5')
  try {
    await checkBob()
    await expect(admin.page.getByTestId('notice')).toContainText(
      'bob needs repair: counters.next_uid is'
    )
    const status = bob.getByRole('cell', { name: 'Needs repair' })
    await expect(status).toHaveAttribute('title', /counters\.next_uid/)

    const owner = await signedIn(browser, USER_B)
    await expect(owner.page.getByRole('alert')).toContainText(
      'this mailbox needs repair'
    )
    await owner.context.close()
  } finally {
    counters('- 5')
    backend('admin_check', '("bob", null)') // releases it for the later tests
  }
  await checkBob()
  await expect(admin.page.getByTestId('notice')).toHaveText(
    'bob: the mailbox is sound.'
  )
  await expect(bob.getByRole('cell', { name: 'Active' })).toBeVisible()

  // A file that cannot be opened now is reported, not held
  backend('dev_hide_file', '("bob", true)')
  try {
    await checkBob()
    await expect(admin.page.getByTestId('notice')).toHaveText(
      'bob: the file cannot be opened now. Check it again later.'
    )
    await expect(bob.getByRole('cell', { name: 'Active' })).toBeVisible()
  } finally {
    backend('dev_hide_file', '("bob", false)')
  }
  await admin.context.close()
})

test('a quarantined message opens as plain text, under a warning', async ({
  browser,
}) => {
  deliver({
    subject: 'Odd ferret',
    body: '<p>Hello <b>ferret</b></p>',
    extraHeaders: { 'X-Email-Canister-Test-Trap': 'yes' },
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await page
    .locator('button.message', { hasText: 'could not be processed' })
    .first()
    .click()
  const warning = page.getByTestId('quarantine-warning')
  await expect(warning).toContainText('crafted to cause harm')
  await expect(page.locator('pre.body.text')).toContainText(
    'Hello <b>ferret</b>'
  )
  await expect(page.locator('iframe.body')).toHaveCount(0)
  await expect(page.getByRole('list', { name: 'Attachments' })).toHaveCount(0)

  await warning
    .getByRole('button', { name: 'Show it formatted anyway' })
    .click()
  await expect(page.frameLocator('iframe.body').locator('b')).toHaveText(
    'ferret'
  )
  await expect(warning).toBeVisible()
  await context.close()
})

test('an existing mailbox gains a member only through its row, once confirmed', async ({
  browser,
}) => {
  // A principal no other test adds anywhere
  const member = principalOf('b9'.repeat(32))
  const { context, page } = await signedIn(browser, ADMIN)
  const row = page.getByTestId('entry-bob')
  await expect(row).toBeVisible()
  const shown = answer(page, false, true, true)
  try {
    // Declined: nothing changes, and the dialog stays
    await addMemberById(page, row, member)
    await expect.poll(() => shown.length).toBe(1)
    expect(shown[0]).toBe(
      `Give ${member} access to all mail in bob@${DOMAIN}? They can read, delete and send from it.`
    )
    await expect(row.getByTitle(member, { exact: true })).toHaveCount(0)

    await giveAccess(page)
    await expect(row.getByTitle(member, { exact: true })).toBeVisible()
    await expect(memberDialog(page)).toHaveCount(0)
    await expect(row.getByRole('button', { name: 'Add member' })).toBeFocused()

    // The canister still refuses one already there
    await addMemberById(page, row, principalOf(USER_B))
    await expect(page.getByRole('alert')).toContainText(
      'already a member of this mailbox'
    )
  } finally {
    // bob stays bob's alone for the other tests
    backend('admin_remove_member', `("bob", principal "${member}")`)
    await context.close()
  }
})

// Petrel and Shag share deck, made in the Admin panel
const PETREL = 'c1'.repeat(32)

const SHAG = 'c2'.repeat(32)

test('the Admin panel makes a shared mailbox, names its members and removes one', async ({
  browser,
}) => {
  const petrel = principalOf(PETREL)
  const shag = principalOf(SHAG)
  const { context, page } = await signedIn(browser, ADMIN)
  await page.getByLabel('Address').fill('deck')
  // Not a number of GB, or one that rounds to no space at all. Too large to
  // convert comes first: a refusal that throws before showing anything would
  // otherwise pass on the alert of the one before.
  for (const quota of ['9'.repeat(309), 'lots', '0x10', '0.0001']) {
    await page.getByLabel('Quota in GB').fill(quota)
    await page.getByRole('button', { name: 'Create', exact: true }).click()
    await expect(page.getByRole('alert')).toHaveText(
      'Enter the quota as a number of GB, at least 0.001, or leave it empty.'
    )
  }
  await expect(page.getByTestId('entry-deck')).toHaveCount(0)

  // No first member: a shared mailbox gets its members one by one
  await page.getByLabel('Quota in GB').fill('1.5')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  const row = page.getByTestId('entry-deck')
  await expect(row).toContainText('1.5 GB')
  await expect(row).toContainText('—')
  // The quota dialog starts from the quota as it is, fraction and all
  // (the click ends only once its dialog is handled)
  const quotaDialog = page.waitForEvent('dialog')
  const clicked = row
    .getByRole('button', { name: 'Quota', exact: true })
    .click()
  const dialog = await quotaDialog
  expect(dialog.defaultValue()).toBe('1.5')
  await dialog.dismiss()
  await clicked
  // and leaves a quota it can show only rounded as it is, when accepted
  backend('admin_set_quota', '("deck", 1_000_000_000)')
  await page.reload()
  const sets = watch(page, 'admin_set_quota')
  const roundedDialog = page.waitForEvent('dialog')
  const reopened = row
    .getByRole('button', { name: 'Quota', exact: true })
    .click()
  // OK on the value the dialog proposes
  const rounded = await roundedDialog
  await rounded.accept(rounded.defaultValue())
  await reopened
  // An action after it starts only once any call it made has ended
  await row.getByRole('button', { name: 'Check' }).click()
  await expect(page.getByTestId('notice')).toHaveText(
    'deck: the mailbox is sound.'
  )
  expect(sets).toHaveLength(0)
  expect(backend('admin_list_entries')).toContain('quota_bytes = 1_000_000_000')
  const shown = answer(page, true, true, true)
  await addMemberById(page, row, petrel)
  await expect(row.getByTitle(petrel, { exact: true })).toBeVisible()
  await addMemberById(page, row, shag)
  await expect(row.getByTitle(shag, { exact: true })).toBeVisible()

  // People lists them, and names them
  const person = page.getByTestId(`person-${petrel}`)
  await expect(person).toContainText('deck')
  await person.getByLabel('Name', { exact: true }).fill('Petrel P')
  await person.getByRole('button', { name: 'Save name' }).click()
  await expect(row).toContainText('Petrel P')
  await expect(person.getByLabel('Name', { exact: true })).toHaveValue(
    'Petrel P'
  )

  // A saved name stays shown while the list reloads, so a second Save
  // cannot write the old one back
  const reloads = [
    await hold(page, 'admin_list_entries'),
    await hold(page, 'admin_people'),
  ]
  await person.getByLabel('Name', { exact: true }).fill('Petrel Q')
  await person.getByRole('button', { name: 'Save name' }).click()
  await Promise.all(reloads.map((reload) => reload.seen))
  await expect(person.getByRole('button', { name: 'Save name' })).toBeEnabled()
  await expect(person.getByLabel('Name', { exact: true })).toHaveValue(
    'Petrel Q'
  )
  // and the reload shows the name stored, even one set meanwhile elsewhere
  backend('admin_set_name', `(principal "${petrel}", "Petrel R")`)
  backend('admin_set_name', `(principal "${shag}", "Petrel R")`)
  for (const reload of reloads) reload.release()
  await expect(person.getByLabel('Name', { exact: true })).toHaveValue(
    'Petrel R'
  )

  const member = await signedIn(browser, SHAG)
  await expect(member.page.getByTestId('address')).toHaveText(`deck@${DOMAIN}`)

  // Removing a member takes the mailbox away from them, once confirmed by
  // their User ID: two members can have the same name
  const removing = `Petrel R (${shag})`
  await row
    .getByRole('button', { name: `Remove ${removing} from deck` })
    .click()
  await expect.poll(() => shown.length).toBe(3)
  expect(shown[2]).toBe(
    `Remove ${removing} from deck@${DOMAIN}? They lose access to all of its mail at once.`
  )
  await expect(row.getByTitle(shag, { exact: true })).toHaveCount(0)
  // People keeps them by their name, to be chosen again, until it is removed
  const removed = page.getByTestId(`person-${shag}`)
  await expect(removed.getByRole('cell').nth(2)).toHaveText('—')
  await removed.getByLabel('Name', { exact: true }).fill('')
  await removed.getByRole('button', { name: 'Save name' }).click()
  await expect(removed).toHaveCount(0)
  await member.page.reload()
  await expect(
    member.page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()

  // An empty name removes it
  await person.getByLabel('Name', { exact: true }).fill('')
  await person.getByRole('button', { name: 'Save name' }).click()
  await expect(row).not.toContainText('Petrel R')
  await Promise.all([context.close(), member.context.close()])
})

test('a member is added only to the mailbox the Admin panel listed', async ({
  browser,
}) => {
  backend(
    'admin_create_mailbox',
    '(record { local = "skerry"; quota_bytes = null; first_member = null })'
  )
  const { context, page } = await signedIn(browser, ADMIN)
  const row = page.getByTestId('entry-skerry')
  await expect(row).toBeVisible()
  // Meanwhile the address is purged and given out again
  backend('admin_set_disabled', '("skerry", true)')
  while (!backend('admin_purge', '("skerry")').includes('remaining = 0 '));
  backend(
    'admin_create_mailbox',
    '(record { local = "skerry"; quota_bytes = null; first_member = null })'
  )
  // A principal no other test uses
  const member = principalOf('c4'.repeat(32))
  answer(page, true, true, true)
  await addMemberById(page, row, member)
  await expect(page.getByRole('alert')).toHaveText(
    'skerry was created again since it was listed. Reload, and check that it is the mailbox you mean.'
  )
  await expect(row.getByTitle(member, { exact: true })).toHaveCount(0)
  // Reloaded, as the refusal says, the list names the new mailbox
  await page.reload()
  await expect(row).toBeVisible()
  // The anonymous principal is never a member
  await addMemberById(page, row, '2vxsx-fae')
  await expect(page.getByRole('alert')).toContainText(
    'the anonymous principal cannot be a member'
  )
  await addMemberById(page, row, member)
  await expect(row.getByTitle(member, { exact: true })).toBeVisible()
  await context.close()
})

test('the Admin panel starts no action while another runs', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  const { seen, release } = await hold(page, 'admin_check')
  await page
    .getByTestId('entry-alice')
    .getByRole('button', { name: 'Check' })
    .click()
  await seen
  const bob = page.getByTestId('entry-bob')
  const waiting = [
    ...['Add member', 'Disable', 'Quota', 'Retry stuck mail', 'Check'].map(
      (name) => bob.getByRole('button', { name })
    ),
    page.getByRole('button', { name: 'Create', exact: true }),
    page.getByRole('button', { name: 'Save domain' }),
    page.getByRole('button', { name: 'Save bridge' }),
    // The reload when it ends would undo what is typed in Domain and Bridge
    page.getByRole('button', { name: 'Add person' }),
    page
      .getByTestId(`person-${principalOf(USER_B)}`)
      .getByRole('button', { name: 'Make admin' }),
    page.getByLabel('First member'),
    page.getByLabel('Address'),
    page.getByLabel('Domain', { exact: true }),
    page.getByLabel('Bridge', { exact: true }),
  ]
  try {
    for (const button of waiting) await expect(button).toBeDisabled()
  } finally {
    release()
  }
  for (const button of waiting) await expect(button).toBeEnabled()
  await context.close()
})

test('the Admin panel gives the focus back when an action ends', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  const domain = page.getByLabel('Domain', { exact: true })
  await expect(domain).toHaveValue(DOMAIN)
  await domain.press('Enter')
  // Only the empty note bar is left: the action has ended
  await expect(page.getByRole('status').filter({ hasText: /./ })).toHaveCount(0)
  await expect(domain).toBeFocused()
  await context.close()
})

test('the Admin panel can act while its list does not load', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  await expect(page.getByTestId('entry-alice')).toBeVisible()
  const { seen, release } = await hold(page, 'admin_list_entries')
  try {
    await page
      .getByTestId('entry-alice')
      .getByRole('button', { name: 'Check' })
      .click()
    await expect(page.getByTestId('notice')).toContainText('alice')
    await seen
    await expect(
      page.getByRole('button', { name: 'Create', exact: true })
    ).toBeEnabled()
  } finally {
    release()
  }
  await context.close()
})

test('the Admin panel keeps a setting being typed while its list reloads', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  const domain = page.getByLabel('Domain', { exact: true })
  await expect(domain).toHaveValue(DOMAIN)
  const { seen, release } = await hold(page, 'admin_list_entries')
  await page
    .getByTestId('entry-alice')
    .getByRole('button', { name: 'Check' })
    .click()
  await seen
  await domain.fill('typed.example')
  release()
  // The reload has ended once a second one starts and ends
  await page
    .getByTestId('entry-alice')
    .getByRole('button', { name: 'Check' })
    .click()
  await expect(page.getByTestId('notice')).toContainText('alice')
  await expect(page.getByRole('status').filter({ hasText: '…' })).toHaveCount(0)
  await expect(domain).toHaveValue('typed.example')
  await context.close()
})

test('the Admin panel shows a saved domain as the canister stores it', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  const domain = page.getByLabel('Domain', { exact: true })
  await expect(domain).toHaveValue(DOMAIN)
  try {
    await domain.fill(DOMAIN.toUpperCase())
    await page.getByRole('button', { name: 'Save domain' }).click()
    await expect(domain).toHaveValue(DOMAIN)
    // and follows a change made elsewhere
    backend('admin_set_domain', '("elsewhere.example")')
    await page
      .getByTestId('entry-alice')
      .getByRole('button', { name: 'Check' })
      .click()
    await expect(domain).toHaveValue('elsewhere.example')
  } finally {
    backend('admin_set_domain', `("${DOMAIN}")`)
    await context.close()
  }
})

test('the Admin panel refuses a user ID that is not a principal', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  await firstMemberById(page, 'not-a-principal')
  await page.getByLabel('Address').fill('zed')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  const refusal = 'That is not a whole User ID.'
  await expect(page.getByRole('alert')).toContainText(refusal)
  await expect(page.getByTestId('entry-zed')).toHaveCount(0)
  // Nor are spaces taken for no first member
  await page.getByLabel('User ID', { exact: true }).fill('  ')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  await expect(
    page.locator('input:invalid[aria-label="User ID"]')
  ).toBeVisible()
  // Nor does Add member, whose dialog says so and stays
  await addMemberById(page, page.getByTestId('entry-bob'), 'not-a-principal')
  await expect(memberDialog(page).getByRole('alert')).toContainText(refusal)
  await context.close()
})

test('a refused first member creates no mailbox, and the retry creates it', async ({
  browser,
}) => {
  // zcrew sorts after team, which the user sees first
  const { context, page } = await signedIn(browser, ADMIN)
  await firstMemberById(page, '2vxsx-fae')
  await page.getByLabel('Address').fill('zcrew')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  await expect(page.getByRole('alert')).toContainText('anonymous')
  expect(backend('admin_list_entries')).not.toContain('local = "zcrew"')
  await firstMemberById(page, principalOf(USER_C))
  await page.getByLabel('Address').fill('zcrew')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  await expect(
    page
      .getByTestId('entry-zcrew')
      .getByTitle(principalOf(USER_C), { exact: true })
  ).toBeVisible()
  await expect(page.getByRole('alert')).toHaveCount(0)
  await context.close()
})

test('an address in use the panel does not know of is not shared by mistake', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, ADMIN)
  await expect(page.getByTestId('entry-alice')).toBeVisible()
  // Created elsewhere, after this panel loaded its list
  backend(
    'admin_create_mailbox',
    '(record { local = "zmoor"; quota_bytes = null; first_member = null })'
  )
  await page.route('**/api/*/canister/*/*', (route) =>
    callsTo(route.request(), 'admin_list_entries')
      ? route.fulfill({ status: 500, body: 'down' })
      : route.fallback()
  )
  // A principal no other test adds anywhere
  const member = principalOf('a8'.repeat(32))
  await firstMemberById(page, member)
  await page.getByLabel('Address').fill('zmoor')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  await expect(
    page.getByRole('alert').filter({ hasText: 'already exists' })
  ).toBeVisible()
  expect(backend('admin_list_entries')).not.toContain(member)
  await context.close()
})

test("the admin's meeting rooms show for every member, who cannot change them", async ({
  browser,
}) => {
  const link = 'https://oc.app/group/ryjl3-tyaaa-aaaaa-aaaba-cai'
  const admin = await signedIn(browser, ADMIN)
  const list = admin.page.getByRole('list', {
    name: 'Everyone’s meeting rooms',
  })
  await admin.page.getByRole('button', { name: 'Add room' }).click()
  await admin.page.getByLabel('Room name').fill('Team')
  await admin.page.getByLabel('Room link').fill(`${link}?code=77`)
  await admin.page.getByRole('button', { name: 'Save room' }).click()
  await expect(list).toContainText('Team')
  await expect(list).toContainText('members only')
  await admin.context.close()

  // Members only: stored without the invite code, and in alice's list
  const alice = await asAlice()
  const rooms = await alice.mail_meeting_rooms('alice')
  expect(rooms.deployment.map((r) => [r.name, r.link])).toEqual([
    ['Team', link],
  ])
  // which she cannot change, nor delete
  const id = rooms.deployment[0].id
  await expect(
    alice.mail_meeting_room_put('alice', { id, name: 'Mine', link })
  ).rejects.toThrow('no such room')
  await expect(alice.mail_meeting_room_delete('alice', id)).rejects.toThrow(
    'no such room'
  )
  expect(backend('admin_meeting_rooms')).toContain('"Team"')
})

test('a mailbox and its members share a row colour, unlike the next ones', async ({
  browser,
}) => {
  for (const options of [
    { colorScheme: 'light' },
    { colorScheme: 'dark' },
    { colorScheme: 'light', viewport: PHONE },
  ] as const) {
    const { context, page } = await signedIn(browser, ADMIN, options)
    const rows = page.locator('tr[data-testid^="entry-"]')
    await expect(rows.nth(2)).toBeVisible()
    // As drawn: the row's own colour, or the table's under it
    const colours = await rows.evaluateAll((all) =>
      all.map((row) => {
        const own = getComputedStyle(row).backgroundColor
        return own === 'rgba(0, 0, 0, 0)'
          ? getComputedStyle(row.closest('table')!).backgroundColor
          : own
      })
    )
    expect(colours[1]).not.toBe(colours[0])
    colours.forEach((colour, i) => expect(colour).toBe(colours[i % 2]))
    await context.close()
  }
})

// Two people of one name, in no mailbox
const DUNLIN = 'd7'.repeat(32)
const DUNLIN_2 = 'd8'.repeat(32)

test('a member is chosen by name from the people not in the mailbox yet', async ({
  browser,
}) => {
  const [one, two] = [principalOf(DUNLIN), principalOf(DUNLIN_2)]
  backend('admin_set_name', `(principal "${two}", "Dunlin")`)
  const { context, page } = await signedIn(browser, ADMIN)
  // Added by hand, as someone who signed in and sent their User ID
  await page.getByLabel('New person’s name').fill('Dunlin')
  await page.getByLabel('New person’s ID').fill(one)
  await page.getByRole('button', { name: 'Add person' }).click()
  const person = page.getByTestId(`person-${one}`)
  await expect(person.getByLabel('Name', { exact: true })).toHaveValue('Dunlin')
  expect(backend('admin_list_entries')).not.toContain(one)
  // Once: a name they have is changed in their row
  await page.getByLabel('New person’s name').fill('Other')
  await page.getByLabel('New person’s ID').fill(one)
  await page.getByRole('button', { name: 'Add person' }).click()
  await expect(page.getByRole('alert')).toContainText('is in People already')
  // Nor is a name given elsewhere, which this list does not show yet, replaced
  const late = principalOf('da'.repeat(32))
  backend('admin_set_name', `(principal "${late}", "Godwit")`)
  await page.getByLabel('New person’s ID').fill(late)
  await page.getByRole('button', { name: 'Add person' }).click()
  await expect(page.getByRole('alert')).toContainText(`${late} is in People`)
  expect(backend('admin_people')).toContain('"Godwit"')
  // Nobody is the anonymous principal
  await page.getByLabel('New person’s ID').fill('2vxsx-fae')
  await page.getByRole('button', { name: 'Add person' }).click()
  await expect(page.getByRole('alert')).toContainText('not signed in')
  expect(backend('admin_people')).not.toContain('"2vxsx-fae"')

  // The first member of a new mailbox, told apart by the start of their ID
  const first = page.getByLabel('First member')
  const short = (id: string) => `Dunlin (${id.slice(0, 11)}…)`
  await expect(first.getByRole('option', { name: short(two) })).toHaveCount(1)
  await page.getByLabel('Address').fill('mudflat')
  await first.selectOption(short(one))
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  const row = page.getByTestId('entry-mudflat')
  await expect(row.getByTitle(one, { exact: true })).toBeVisible()
  await expect(row.getByTitle(two, { exact: true })).toHaveCount(0)
  await expect(first).toHaveValue('')

  // Who was picked and lost their name since is no longer picked, nor again
  // once the name is back
  await first.selectOption(short(one))
  await person.getByLabel('Name', { exact: true }).fill('')
  await person.getByRole('button', { name: 'Save name' }).click()
  await expect(first).toHaveValue('')
  await person.getByLabel('Name', { exact: true }).fill('Dunlin')
  await person.getByRole('button', { name: 'Save name' }).click()
  await expect(first.getByRole('option', { name: short(one) })).toHaveCount(1)
  await expect(first).toHaveValue('')
  await page.getByLabel('Address').fill('saltpan')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  const saltpan = page.getByTestId('entry-saltpan')
  await expect(saltpan.getByRole('cell').nth(1)).toHaveText('—')

  // The dialog leaves the member out, starts on the list and adds nobody
  // until someone is chosen and confirmed
  const shown = answer(page, true)
  await row.getByRole('button', { name: 'Add member' }).click()
  const list = memberDialog(page).getByLabel('Person')
  await expect(list).toBeFocused()
  await expect(list.getByRole('option', { name: short(one) })).toHaveCount(0)
  await giveAccess(page)
  await expect(memberDialog(page).getByRole('alert')).toHaveText(
    'Choose who to add.'
  )
  expect(shown).toEqual([])
  await list.selectOption(short(two))
  await giveAccess(page)
  await expect(row.getByTitle(two, { exact: true })).toBeVisible()
  expect(shown).toEqual([
    `Give Dunlin (${two}) access to all mail in mudflat@${DOMAIN}? They can read, delete and send from it.`,
  ])
  await context.close()
})

test('an admin is made and removed in People, each confirmed', async ({
  browser,
}) => {
  const id = principalOf(DUNLIN)
  const api = await asUser(DUNLIN, env.url, env.backend)
  const { context, page } = await signedIn(browser, ADMIN)
  const person = page.getByTestId(`person-${id}`)
  const role = person.getByRole('cell').nth(3)
  const make = person.getByRole('button', { name: 'Make admin' })
  // A name and a mailbox give no role
  await expect(role).toHaveText('—')
  await expect(api.admin_people()).rejects.toThrow('admins only')
  // A controller's is not given or taken here
  const controller = page.getByTestId(`person-${principalOf(ADMIN)}`)
  await expect(controller.getByRole('cell').nth(3)).toHaveText('Controller')
  await expect(controller.getByRole('button', { name: /admin/i })).toHaveCount(
    0
  )

  const shown = answer(page, false, true)
  await make.click()
  await expect.poll(() => shown.length).toBe(1)
  expect(shown[0]).toContain(`Make Dunlin (${id}) an admin?`)
  expect(shown[0]).toContain('everything on this page but change the bridge')
  expect(shown[0]).toContain(
    'They can add anyone, themselves included, to any mailbox, and then read its mail.'
  )
  await expect(role).toHaveText('—')
  expect((await api.mail_me()).is_admin).toBe(false)
  await make.click()
  await expect(role).toHaveText('Admin')
  await context.close()

  // They have the Admin page, beside their own mailbox, and take the role
  // away from themselves: they are back in that mailbox
  const theirs = await signedIn(browser, DUNLIN)
  // A clock the test moves on, from the page's next load
  await theirs.page.clock.install()
  await theirs.page.reload()
  await expect(theirs.page.getByTestId('address')).toHaveText(
    `mudflat@${DOMAIN}`
  )
  await navButton(theirs.page, 'Admin').click()
  await expect(theirs.page.getByTestId('entry-alice')).toBeVisible()
  const asked = answer(theirs.page, true)
  await theirs.page
    .getByTestId(`person-${id}`)
    .getByRole('button', { name: 'Remove admin role' })
    .click()
  await expect(
    theirs.page.getByRole('heading', { name: 'Administration' })
  ).toHaveCount(0)
  expect(asked[0]).toContain(`Take the admin role from Dunlin (${id})?`)
  expect(asked[0]).toContain('This is you')
  await expect(navButton(theirs.page, 'Admin')).toHaveCount(0)
  await expect(navButton(theirs.page, 'Inbox')).toHaveAttribute(
    'aria-current',
    'true'
  )
  await expect(api.admin_list_entries()).rejects.toThrow('admins only')
  // An update call is refused before it is accepted, in words the webmail
  // shows as they are
  const { principal } = await api.mail_me()
  const refused = await api.admin_set_name(principal, 'x').then(
    () => '',
    (error: unknown) => errorText(error)
  )
  expect(refused).toBe('admins only')
  // Given back, the role shows again at the next refresh, and takes them
  // nowhere by itself
  const again = `(principal "${id}")`
  backend('admin_add_admin', again)
  await theirs.page.clock.fastForward(31_000)
  await expect(navButton(theirs.page, 'Admin')).toBeVisible()
  await expect(navButton(theirs.page, 'Inbox')).toHaveAttribute(
    'aria-current',
    'true'
  )
  backend('admin_remove_admin', again)
  await theirs.context.close()
})

test('an admin in no mailbox has the Admin page, until the role is gone', async ({
  browser,
}) => {
  const seed = 'd9'.repeat(32)
  const role = `(principal "${principalOf(seed)}")`
  backend('admin_add_admin', role)
  const { context, page } = await signedIn(browser, seed)
  await expect(page.getByTestId('entry-alice')).toBeVisible()
  // They see the bridge, which only a controller changes
  await expect(page.getByRole('button', { name: 'Save domain' })).toBeVisible()
  await expect(page.getByRole('button', { name: 'Save bridge' })).toHaveCount(0)
  const bridge = page.getByLabel('Bridge', { exact: true })
  await expect(bridge).toHaveValue(env.stub)
  await expect(bridge).not.toBeEditable()
  await expect(
    page.getByText('Only a controller of the canister')
  ).toBeVisible()
  // They stay on it once they are a member of one
  await firstMemberById(page, principalOf(seed))
  await page.getByLabel('Address').fill('zostera')
  await page.getByRole('button', { name: 'Create', exact: true }).click()
  await expect(navButton(page, 'Inbox')).toBeVisible()
  await expect(navButton(page, 'Admin')).toHaveAttribute('aria-current', 'true')
  await expect(page.getByTestId('entry-zostera')).toBeVisible()
  backend(
    'admin_remove_member',
    `("zostera", principal "${principalOf(seed)}")`
  )
  backend('admin_remove_admin', role)
  await page.reload()
  await expect(
    page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  await context.close()
})
