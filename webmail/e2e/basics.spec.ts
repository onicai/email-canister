// The webmail tests of the basics: onboarding, reading, rendering, composing
// and sending.
// Each spec file runs on a backend of its own (freshBackend in support.ts).

import { readFileSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  expect,
  test,
  type Locator,
  type Page,
  type Request,
  type Route,
} from '@playwright/test'
import { asUser } from './as_user'
import { env } from './local'
import {
  ADMIN,
  asAlice,
  backend,
  bodyOf,
  callsTo,
  chooseMailbox,
  compose,
  deliver,
  DOMAIN,
  download,
  endSignIn,
  firstMemberById,
  freshBackend,
  joinTeam,
  menu,
  nav,
  openMail,
  openMenu,
  PIXEL,
  principalOf,
  reader,
  refreshList,
  roleColour,
  send,
  sentMessage,
  sha256,
  signedIn,
  signInAgain,
  signOut,
  stub,
  USER_A,
  USER_B,
  USER_D,
  viewSent,
  waitDrained,
} from './support'

test.describe.configure({ mode: 'serial' })

test.beforeAll(() => freshBackend({ onboard: false }))

test('serves a strict content security policy, caching that shows a new deploy, and the SMTP handoff', async ({
  page,
}) => {
  const loaded: string[] = []
  page.on('response', (reply) => {
    if (/\/(assets\/[^/]+|brand\.css)$/.test(new URL(reply.url()).pathname))
      loaded.push(reply.url())
  })
  // Through the browser, because Node does not resolve *.localhost
  const response = await page.goto(env.url)
  const headers = await response!.allHeaders()
  // The page is checked for a new version on each load
  expect(headers['cache-control']).toBe('no-cache')
  const policy = headers['content-security-policy']
  expect(policy).toContain("default-src 'none'")
  expect(policy).toContain("script-src 'self'")
  // https: for the message frames' images, which their own policy holds back
  expect(policy).toContain("img-src 'self' data: https:;")
  expect(policy).toContain("font-src 'self';")
  expect(policy).toContain("connect-src 'self' https://icp0.io;")
  expect(policy).toContain("frame-src 'none';")
  expect(policy).toContain("frame-ancestors 'none'")
  expect(headers['cross-origin-opener-policy']).toBe('same-origin-allow-popups')
  const handoff = await page.evaluate(async () => {
    const reply = await fetch('/.well-known/ic-smtp-canister-id')
    return reply.text()
  })
  expect(handoff.trim()).toBe(env.backend)

  // The build's files, whose names carry a hash of their content, are kept
  // for good; the brand's, whose names stay, are checked like the page. The
  // other headers apply to them too.
  await expect
    .poll(() => loaded.filter((url) => /\.js$/.test(url)).length)
    .toBeGreaterThan(0)
  expect(loaded.some((url) => /\/assets\/[^/]+\.css$/.test(url))).toBe(true)
  expect(loaded.some((url) => /\/brand\.css$/.test(url))).toBe(true)
  // A copy: each check's own fetch is a response too
  for (const url of new Set(loaded)) {
    const reply = await page.evaluate(async (url) => {
      const reply = await fetch(url, { cache: 'no-store' })
      return {
        cache: reply.headers.get('cache-control'),
        policy: reply.headers.get('content-security-policy'),
      }
    }, url)
    expect(reply.cache, url).toBe(
      /\/brand\.css$/.test(url)
        ? 'no-cache'
        : 'public, max-age=31536000, immutable'
    )
    expect(reply.policy, url).toContain("default-src 'none'")
  }
})

test('a page that opens the webmail keeps no handle on it', async ({
  context,
}) => {
  await context.route('https://opener.example.test/', (route) =>
    route.fulfill({ contentType: 'text/html', body: '<p>opener</p>' })
  )
  const opener = await context.newPage()
  await opener.goto('https://opener.example.test/')
  const [webmail] = await Promise.all([
    context.waitForEvent('page'),
    opener.evaluate((url) => {
      ;(window as unknown as { opened: Window | null }).opened =
        window.open(url)
    }, env.url),
  ])
  await webmail.waitForLoadState()
  await expect(
    webmail.getByRole('heading', { name: 'Test Mail' })
  ).toBeVisible()
  // Cut off, the handle reads as a closed window: it cannot count the
  // webmail's frames or change its address
  await expect
    .poll(() =>
      opener.evaluate(
        () => (window as unknown as { opened: Window | null }).opened?.closed
      )
    )
    .toBe(true)
})

test("shows the deployment's brand, from e2e/brand", async ({ page }) => {
  await page.goto(env.url)
  await expect(page).toHaveTitle('Test <Mail> & Co')
  await expect(page.getByRole('heading', { name: 'Test Mail' })).toBeVisible()
  await expect(page.getByText('A brand for the browser tests.')).toBeVisible()
  const logo = page.locator('img.logo')
  await expect
    .poll(() => logo.evaluate((image: HTMLImageElement) => image.naturalWidth))
    .toBeGreaterThan(0)
  expect(
    await logo.evaluate((image: HTMLImageElement) => image.currentSrc)
  ).toMatch(/logo-light\.svg$/)
  const role = (name: string) =>
    page.evaluate(
      (role) =>
        getComputedStyle(document.documentElement)
          .getPropertyValue(role)
          .trim(),
      name
    )
  expect(await role('--action')).toBe('#1d5e8c')
  expect(await role('--action-text')).toBe('#0b4a75')

  await page.emulateMedia({ colorScheme: 'dark' })
  await expect
    .poll(() => logo.evaluate((image: HTMLImageElement) => image.currentSrc))
    .toMatch(/logo-dark\.svg$/)
  expect(await role('--action')).toBe('#7fc1f0')
  expect(await role('--action-text')).toBe('#9ccff3')

  const icon = await page.evaluate(async () => {
    const reply = await fetch(
      document.querySelector<HTMLLinkElement>('link[rel="icon"]')!.href
    )
    return { status: reply.status, type: reply.headers.get('content-type') }
  })
  expect(icon).toEqual({ status: 200, type: 'image/svg+xml' })
})

test('onboards two users through the Admin panel', async ({ browser }) => {
  const a = await signedIn(browser, USER_A)
  await expect(
    a.page.getByRole('heading', { name: 'Not activated yet' })
  ).toBeVisible()
  const principalA = (await a.page.getByTestId('principal').textContent())!
  expect(principalA).toBe(principalOf(USER_A))

  const b = await signedIn(browser, USER_B)
  const principalB = (await b.page.getByTestId('principal').textContent())!

  const admin = await signedIn(browser, ADMIN)
  await expect(
    admin.page.getByRole('heading', { name: 'Administration' })
  ).toBeVisible()
  for (const [principal, local] of [
    [principalA, 'alice'],
    [principalB, 'bob'],
  ]) {
    await firstMemberById(admin.page, principal)
    await admin.page.getByLabel('Address').fill(local)
    await admin.page
      .getByRole('button', { name: 'Create', exact: true })
      .click()
    await expect(
      admin.page
        .getByTestId(`entry-${local}`)
        .getByTitle(principal, { exact: true })
    ).toBeVisible()
  }

  // Creating never adds anyone to a mailbox that exists
  await firstMemberById(admin.page, principalB)
  await admin.page.getByLabel('Address').fill('alice')
  await admin.page.getByRole('button', { name: 'Create', exact: true }).click()
  // and says what each way on does, sharing and purging alike
  await expect(admin.page.getByRole('alert')).toHaveText(
    'alice already exists. To give someone access to all of its mail, add them as a member. To give the address to someone new, disable and purge it first, which deletes its mail.'
  )
  await expect(
    admin.page
      .getByTestId('entry-alice')
      .getByTitle(principalB, { exact: true })
  ).toHaveCount(0)

  await a.page.reload()
  await expect(a.page.getByTestId('address')).toHaveText(`alice@${DOMAIN}`)
  await expect(
    nav(a.page).getByRole('button', { name: 'Blocked senders' })
  ).toBeVisible()
  await expect(a.page.getByRole('button', { name: 'Admin' })).toHaveCount(0)
  await expect(a.page.locator('.brand img.logo')).toBeVisible()
  await b.page.reload()
  await expect(b.page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)

  await Promise.all([
    a.context.close(),
    b.context.close(),
    admin.context.close(),
  ])
})

test('reads, flags, searches and deletes mail, privately', async ({
  browser,
}) => {
  deliver({
    subject: 'Quarterly walrus',
    body: '<p>The <b>walrus</b> budget.</p>',
  })
  await waitDrained()

  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'walrus')
  await expect(page.getByTestId('subject')).toHaveText('Quarterly walrus')
  await expect(page.frameLocator('iframe.body').locator('b')).toHaveText(
    'walrus'
  )
  await expect(page.locator('iframe.body')).toHaveAttribute('sandbox', SANDBOX)
  await expect(page.locator('button.message').first()).not.toHaveClass(/unread/)

  const other = await signedIn(browser, USER_B)
  await other.page.getByLabel('Search mail').fill('walrus')
  await other.page.getByLabel('Search mail').press('Enter')
  await expect(other.page.getByText('No matches.')).toBeVisible()
  await other.context.close()

  const admin = await signedIn(browser, ADMIN)
  await expect(admin.page.getByTestId('entry-alice')).toBeVisible()
  expect(await admin.page.content()).not.toContain('walrus')
  await admin.context.close()

  // To Trash, at once, with an Undo
  await page.getByRole('button', { name: 'Delete', exact: true }).click()
  await expect(page.getByText('No matches.')).toBeVisible()
  await expect(page.getByTestId('toast')).toHaveText(/Message moved to Trash/)
  await context.close()
})

// The envelope's domain, shown when it is not exactly the From domain
for (const [word, from, envelopeUser, envelopeDomain, via] of [
  [
    'otter',
    'Bank <ceo@bank.example>',
    'sender',
    'amazonses.com',
    'via amazonses.com',
  ],
  // A group names no address, so nothing matches
  [
    'marten',
    'Bank: ceo@bank.example;',
    'sender',
    'attacker.example',
    'via attacker.example',
  ],
  [
    'vole',
    'Bank <ceo@bank.example>',
    'sender',
    'x.bank.example',
    'via x.bank.example',
  ],
  // A lookalike with a Cyrillic "а", sent from the punycode domain it owns
  [
    'lynx',
    'Bank <ceo@bаnk.example>',
    'sender',
    'xn--bnk-6cd.example',
    'via xn--bnk-6cd.example',
  ],
  // The null reverse-path, <>
  ['stoat', 'Bank <ceo@bank.example>', '', '', 'via an unnamed domain'],
] as const) {
  test(`names the delivering domain, ${word}`, async ({ browser }) => {
    deliver({
      subject: `Delivered ${word}`,
      body: '<p>x</p>',
      from,
      envelopeUser,
      envelopeDomain,
    })
    await waitDrained()
    const { context, page } = await signedIn(browser, USER_A)
    await openMail(page, word)
    await expect(page.getByTestId('via')).toContainText(via)
    await expect(page.getByRole('alert')).toHaveCount(0)
    await context.close()
  })
}

// As the composer writes it (the provider only sends HTML), and as mail clients write text, links and quotes
for (const [colorScheme, word, body] of [
  ['light', 'heron', '<div style="white-space:pre-wrap">heron</div>'],
  ['dark', 'egret', '<div style="white-space:pre-wrap">egret</div>'],
  [
    'dark',
    'wren',
    '<div dir="ltr">wren <a href="https://example.com/">a link</a></div>',
  ],
  [
    'dark',
    'robin',
    '<div dir="ltr">robin</div><div class="quote"><blockquote class="quote" ' +
      'style="margin:0px 0px 0px 0.8ex;border-left:1px solid rgb(204,204,204);padding-left:1ex">quoted</blockquote></div>' +
      '<div dir="ltr" class="signature" data-mail="signature">Robin</div>',
  ],
  // A reply from a webmail service: the quote holds the composer's mail and its pixel,
  // and a <br clear="all"> comes before the signature
  [
    'dark',
    'turnstone',
    '<div dir="ltr">turnstone</div><br><div class="quote quote_container">' +
      '<div dir="ltr" class="attr">On Wed, Nov 18, 2026 at 9:01\u202fPM &lt;<a href="mailto:team@example.com">' +
      'team@example.com</a>&gt; wrote:<br></div><blockquote class="quote" ' +
      'style="margin:0px 0px 0px 0.8ex;border-left:1px solid rgb(204,204,204);padding-left:1ex">' +
      '<div style="white-space:pre-wrap">quoted</div>\n<img alt="" src="https://a1b2c3d4.r.us-east-1.awstrack.me/I0/' +
      '0100000000000000-00000000-0000-0000-0000-000000000000-000000/AAAAAAAAAAAAAAAAAAAAAAAAAAA=473" ' +
      'style="display: none; width: 1px; height: 1px;">\n</blockquote></div><div><br clear="all"></div><div><br></div>' +
      '<span class="signature_prefix">-- </span><br><div dir="ltr" class="signature"><div dir="ltr">' +
      '<div style="font-size:small">Robin</div></div></div>',
  ],
  [
    'dark',
    'finch',
    '<p>finch</p><blockquote type="cite" cite="mid:x@example.com"><pre class="moz-quote-pre" wrap="">quoted</pre></blockquote>',
  ],
  // A mail service's open-tracking pixel, which the frame never loads
  [
    'dark',
    'sanderling',
    '<div style="white-space:pre-wrap">sanderling</div><img alt src="https://a1b2c3d4.r.us-east-1.awstrack.me/I0/' +
      '0100000000000000-00000000-0000-0000-0000-000000000000-000000/AAAAAAAAAAAAAAAAAAAAAAAAAAA=473" ' +
      'style="display: none; width: 1px; height: 1px;">',
  ],
  // A drawing the frame leaves out paints nothing
  [
    'dark',
    'guillemot',
    '<p>guillemot</p><svg width="8" height="8"><rect width="8" height="8" fill="#000000"/></svg>',
  ],
  // A link or meta the frame leaves out paints nothing
  [
    'dark',
    'pipit',
    '<link rel="stylesheet" href="https://t.example/s.css">' +
      '<meta property="og:title" content="x"><p>pipit</p>',
  ],
  // Other services' pixels, and "data:" in a remote image's query
  [
    'dark',
    'knot',
    '<p>knot</p><img src="https://t.example/o.gif?ref=data:x" width="1" height="1" border="0" ' +
      'style="border:0;opacity:0;max-height:1px" loading="lazy" alt="" data-id="123">',
  ],
] as const) {
  test(`plain mail takes the brand's colours, ${colorScheme}, ${word}`, async ({
    browser,
  }) => {
    deliver({ subject: `Plain ${word}`, body })
    await waitDrained()
    const { context, page } = await signedIn(browser, USER_A, { colorScheme })
    await openMail(page, word)
    await expect(bodyOf(page)).toHaveCSS(
      'background-color',
      await roleColour(page, '--surface-raised')
    )
    await expect(bodyOf(page)).toHaveCSS(
      'color',
      await roleColour(page, '--ink')
    )
    if (word === 'wren') {
      // e2e/brand gives links a colour apart from the button's
      const link = await roleColour(page, '--action-text')
      expect(link).not.toBe(await roleColour(page, '--action'))
      await expect(bodyOf(page).locator('a')).toHaveCSS('color', link)
    }
    await expect(page.getByTestId('via')).toHaveCount(0)
    await context.close()
  })
}

// An inline image the message carries itself, which the frame shows
const RELATED =
  `--related\r\nContent-Type: text/html; charset=utf-8\r\n\r\n<p>dotterel</p><img src="cid:logo@sender.example">\r\n` +
  `--related\r\nContent-Type: image/png\r\nContent-Transfer-Encoding: base64\r\n` +
  `Content-ID: <logo@sender.example>\r\nContent-Disposition: inline\r\n\r\n${PIXEL}\r\n--related--\r\n`

for (const [word, body, contentType] of [
  ['puffin', '<p style="color:#000000">puffin</p>'],
  ['gannet', '<p style=color:#000000>gannet</p>'],
  ['shag', `<p>shag</p><img src="data:image/png;base64,${PIXEL}">`],
  [
    'skua',
    '<div style="background-image:linear-gradient(#ffffff,#ffffff)"><p>skua</p></div>',
  ],
  ['tern', '<body link="#000080"><p>tern</p></body>'],
  ['petrel', `<p>petrel</p><img srcset="data:image/png;base64,${PIXEL}">`],
  ['fulmar', '<p>fulmar</p><hr color="#000000">'],
  ['kestrel', '<p style="font-size:12px;/*x*/color:#000000">kestrel</p>'],
  ['plover', '<p style="border:1px solid #cccccc">plover</p>'],
  ['dotterel', RELATED, 'multipart/related; boundary="related"'],
  [
    'sandpiper',
    '<table style="background:#f4f4f4"><tr><td><p>sandpiper</p></td></tr></table>',
  ],
  // URL parsing drops the tab, so the frame shows this data: image
  ['stint', `<p>stint</p><img src="da&#9;ta:image/png;base64,${PIXEL}">`],
  // An image the frame cannot load may still paint something of its own
  [
    'dunlin',
    '<p>dunlin</p><img src="https://t.example/p.gif" width="600" height="400" style="background-color:#000000">',
  ],
  [
    'whimbrel',
    `<p>whimbrel</p><img src="https://t.example/p.gif" style="content:url(data:image/png;base64,${PIXEL})">`,
  ],
  [
    'redshank',
    `<p>redshank</p><img src="https://t.example/p.gif" style="border:0;border-image:url(data:image/png;base64,${PIXEL}) 1">`,
  ],
  [
    'greenshank',
    '<p>greenshank</p><img src="https://t.example/p.gif" width="600" height="400" ' +
      `style="border:10px solid;border-image:var(--n, url(data:image/png;base64,${PIXEL})) 30 fill">`,
  ],
]) {
  test(`HTML mail that sets its own colours keeps a white page, ${word}`, async ({
    browser,
  }) => {
    deliver({ subject: `Styled ${word}`, body, contentType })
    await waitDrained()
    const { context, page } = await signedIn(browser, USER_A, {
      colorScheme: 'dark',
    })
    await openMail(page, word)
    await expect(page.locator('iframe.body')).toHaveCSS(
      'background-color',
      'rgb(255, 255, 255)'
    )
    await expect(page.frameLocator('iframe.body').locator('html')).toHaveCSS(
      'color-scheme',
      'light'
    )
    await expect(bodyOf(page).locator('p')).toHaveCSS('color', 'rgb(0, 0, 0)')
    await context.close()
  })
}

for (const [word, element, body] of [
  [
    'cormorant',
    'body',
    '<body bgcolor="#000000" text="#ffffff">cormorant</body>',
  ],
  [
    'kittiwake',
    'html',
    '<style>html{background:#000000;color:#ffffff}</style><p>kittiwake</p>',
  ],
]) {
  test(`HTML mail keeps its own page colours, on ${element}`, async ({
    browser,
  }) => {
    deliver({ subject: `Night ${word}`, body })
    await waitDrained()
    const { context, page } = await signedIn(browser, USER_A)
    await openMail(page, word)
    const frame = page.frameLocator('iframe.body')
    await expect(frame.locator(element)).toHaveCSS(
      'background-color',
      'rgb(0, 0, 0)'
    )
    await expect(frame.locator('body')).toHaveCSS(
      'background-color',
      element === 'body' ? 'rgb(0, 0, 0)' : 'rgba(0, 0, 0, 0)'
    )
    await expect(frame.locator('body')).toHaveCSS('color', 'rgb(255, 255, 255)')
    await context.close()
  })
}

// A message laid out for a 600px column with no layout for a narrow screen,
// as many newsletters are, is shrunk to fit a narrow reader, as phone mail
// apps do. It is measured without its remote images, and one that fits is
// left as it is.
test('a message wider than the reader is shrunk to fit it, measured without its images', async ({
  browser,
}) => {
  const pic = 'https://images.example.test/wide.png'
  deliver({
    subject: 'Wide gannet',
    body:
      `<!DOCTYPE html PUBLIC "-//W3C//DTD XHTML 1.0 Transitional//EN" "http://www.w3.org/TR/xhtml1/DTD/xhtml1-transitional.dtd">` +
      // with a style of its own on its root, which shrinking keeps
      `<html style="outline-color:rgb(1, 2, 3)"><head><style>@media only screen and (max-width:600px) { }</style>` +
      `<!--[if mso]><style>a{text-decoration:none}</style><![endif]--></head><body>` +
      `<table width="100%"><tr><td align="center"><table style="width:600px"><tr>` +
      `<td style="min-width:600px"><img src="${pic}" width="600" height="1" style="display:block;width:600px" alt="">` +
      `<p>gannet</p></td></tr></table></td></tr></table></body></html>`,
  })
  deliver({
    subject: 'Narrow shag',
    body: `<table width="100%" style="max-width:600px"><tr><td><p>shag</p></td></tr></table>`,
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  const requested: string[] = []
  await context.route('https://images.example.test/**', (route) => {
    requested.push(route.request().url())
    return route.abort()
  })
  const frame = page.locator('iframe.body')
  const fits = () =>
    bodyOf(page).evaluate(() => {
      const root = document.documentElement
      return root.scrollWidth <= root.clientWidth
    })
  const phone = { width: 390, height: 844 }
  const desktop = { width: 1280, height: 800 }

  // Wide enough on a desktop
  await page.setViewportSize(desktop)
  await openMail(page, 'gannet')
  await expect(bodyOf(page).getByText('gannet')).toBeVisible()
  await expect(frame).toHaveAttribute('data-fit', '1')
  // Shrunk on a phone, and measured again at the new width
  await page.setViewportSize(phone)
  await expect(frame).toHaveAttribute('data-fit', /^0\.\d+$/)
  await expect.poll(fits).toBe(true)
  expect(
    await bodyOf(page).evaluate(
      () => getComputedStyle(document.documentElement).outlineColor
    )
  ).toBe('rgb(1, 2, 3)')
  await expect(bodyOf(page).getByText('gannet')).toBeVisible()
  await expect(page.locator('iframe.measure')).toHaveCount(0)
  expect(requested).toEqual([])

  // A message that fits by itself is left as it is
  await page.setViewportSize(desktop)
  await openMail(page, 'shag')
  await expect(bodyOf(page).getByText('shag')).toBeVisible()
  await page.setViewportSize(phone)
  // Measured again at the phone's width
  const width = await frame.evaluate((e) => String(e.clientWidth))
  await expect(frame).toHaveAttribute('data-measured', width)
  await expect(frame).toHaveAttribute('data-fit', '1')
  await expect.poll(fits).toBe(true)
  await context.close()
})

test('only what the list of HTML allows reaches the reader, and what it drops keeps its text', async ({
  browser,
}) => {
  deliver({
    subject: 'Listed bittern',
    body:
      `<html><head><title>A title</title>` +
      // Style sheets wrapped as older mail wraps them still apply
      `<style><!-- p.wrapped{color:rgb(1,2,3)} --></style>` +
      `<style>/*<![CDATA[*/ p.cdata{color:rgb(4,5,6)} /*]]>*/</style>` +
      // One made to come apart into markup, were it taken out of its wrapping
      `<style>a<--->->/style><--->->newthing onclick="top.__xss=1" attributionsrc="https://ahead.example.test/s">grown</style>` +
      `</head><body topmargin="0"><p class="wrapped">bittern</p><p class="cdata">cdata</p>` +
      // An element and attributes no rule of the reader's own names
      `<newthing src="https://ahead.example.test/n">kept words</newthing>` +
      `<p id="odd" attributionsrc="https://ahead.example.test/a" onclick="top.__xss=1">para</p>` +
      // Names that would stand in for what the reader asks of the document
      `<img name="querySelectorAll" alt="named"><img name="documentElement" alt="named too">` +
      `<form><input name="matches"></form>` +
      `<o:p>office</o:p></body></html>`,
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'bittern')
  const frame = page.frameLocator('iframe.body')
  const body = bodyOf(page)
  await expect(body.locator('p.wrapped')).toHaveCSS('color', 'rgb(1, 2, 3)')
  await expect(body.locator('p.cdata')).toHaveCSS('color', 'rgb(4, 5, 6)')
  await expect(body).toHaveAttribute('topmargin', '0')
  await expect(frame.locator('newthing')).toHaveCount(0)
  await expect(frame.locator('[attributionsrc], [onclick]')).toHaveCount(0)
  await expect(frame.locator('img[name]')).toHaveCount(0)
  await expect(body).toContainText('kept words')
  await expect(body).toContainText('office')
  await expect(body).not.toContainText('A title')
  expect(
    await frame
      .locator('#odd')
      .evaluate((element) => element.getAttributeNames().sort())
  ).toEqual(['id'])
  await context.close()
})

test('a link in a message opens in a new tab, and only a full web address', async ({
  browser,
}) => {
  const landing = 'https://images.example.test/landing'
  deliver({
    subject: 'Linked avocet',
    body:
      `<p>avocet</p>` +
      `<a href="${landing}" target="_top" ping="https://images.example.test/ping">a web link</a> ` +
      `<a href="javascript:top.__xss=1">a script link</a> ` +
      `<a href="/#bob/trash">a relative link</a> ` +
      `<a href="mailto:x@sender.example">a mail link</a> ` +
      `<a href="https://">an unreadable link</a>` +
      `<img src="data:image/png;base64,${PIXEL}" usemap="#m" alt="A map"><map name="m">` +
      `<area shape="rect" coords="0,0,1,1" href="${landing}" target="_top" alt="An area"></map>`,
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  const asked: { url: string; referer?: string }[] = []
  await context.route('https://images.example.test/**', (route) => {
    const request = route.request()
    asked.push({ url: request.url(), referer: request.headers()['referer'] })
    return route.fulfill({ contentType: 'text/html', body: '<p>landed</p>' })
  })
  await openMail(page, 'avocet')
  const body = bodyOf(page)
  await expect(body.getByText('avocet')).toBeVisible()
  for (const inert of [
    'a script link',
    'a relative link',
    'a mail link',
    'an unreadable link',
  ])
    await expect(body.getByText(inert)).not.toHaveAttribute('href')
  for (const link of [body.getByText('a web link'), body.locator('area')]) {
    await expect(link).toHaveAttribute('target', '_blank')
    await expect(link).toHaveAttribute('rel', 'noopener noreferrer')
    await expect(link).not.toHaveAttribute('ping')
  }
  const [landed] = await Promise.all([
    context.waitForEvent('page'),
    body.getByText('a web link').click(),
  ])
  await landed.waitForLoadState()
  expect(landed.url()).toBe(landing)
  // No handle on the webmail, no referrer, and no report of the click
  expect(await landed.evaluate(() => window.opener)).toBeNull()
  expect(asked).toEqual([{ url: landing, referer: undefined }])
  // The webmail stays as it was, with the message open
  await expect(body.getByText('avocet')).toBeVisible()
  expect(
    await page.evaluate(() => (window as unknown as { __xss?: number }).__xss)
  ).toBeUndefined()
  await context.close()
})

test('a style with a long run of spaces does not hold the reader up', async ({
  browser,
}) => {
  // The pattern this guards took minutes on runs this long
  deliver({
    subject: 'Spaced bunting',
    body:
      `<p>bunting</p><style>p{background:url(${' '.repeat(600_000)}x)}</style>` +
      `<p style="--x:url(${' '.repeat(600_000)}x)">attribute</p>`,
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'bunting')
  await expect(bodyOf(page).getByText('bunting')).toBeVisible()
  await expect(
    reader(page).getByRole('button', { name: 'Show images' })
  ).toHaveCount(0)
  await context.close()
})

test("Refresh, an icon in the list's bar, shows new mail straight away", async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_B)
  await expect(page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)
  // In the bar beside the ⋮, not among its items
  await openMenu(page, 'List actions')
  await expect(
    menu(page, 'List actions').getByRole('button', { name: 'Refresh' })
  ).toHaveCount(0)
  await page.keyboard.press('Escape')
  deliver({ to: 'bob', subject: 'Refresh ibis', body: '<p>x</p>' })
  await waitDrained()
  await refreshList(page)
  await expect(
    page.locator('button.message', { hasText: 'Refresh ibis' })
  ).toBeVisible({ timeout: 5_000 })
  await context.close()
})

// The network's answer to a request whose expiry has passed
function refuseExpiry(route: Route) {
  const now = Date.now()
  const time = (ms: number) =>
    new Date(ms).toISOString().replace('T', ' ').replace('Z', '000000 UTC')
  return route.fulfill({
    status: 400,
    contentType: 'text/plain',
    body:
      'Invalid request expiry: Specified ingress_expiry not within expected range: ' +
      `Minimum allowed expiry: ${time(now)}, ` +
      `Maximum allowed expiry: ${time(now + 330_000)}, ` +
      `Provided expiry: ${time(now - 11_000)}`,
  })
}

test('a list read refused for its expiry, as one signed before a phone slept, is asked again at once, every time', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_B)
  await expect(page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)
  const messages = page.getByRole('region', { name: 'Messages' })
  // A list read gets through only right after one was refused: the next
  // timed refresh comes too late. Not by its bytes: the test's identity signs
  // the same bytes the same way, and a query has no nonce and an expiry
  // rounded to the minute, so one signed anew within that minute is the same
  // request. A real refusal is of one signed minutes before.
  let refusedAt = 0
  await page.route('**/api/*/canister/*/*', (route) => {
    if (!callsTo(route.request(), 'mail_list')) return route.fallback()
    if (Date.now() - refusedAt < 10_000) {
      refusedAt = 0
      return route.fallback()
    }
    refusedAt = Date.now()
    return refuseExpiry(route)
  })
  // The agent itself asks again only at its first refusal: the second and
  // later ones are the page's
  for (const bird of ['Signed ibis', 'Signed stilt', 'Signed godwit']) {
    deliver({ to: 'bob', subject: bird, body: '<p>x</p>' })
    await waitDrained()
    await refreshList(page)
    await expect(
      page.locator('button.message', { hasText: bird })
    ).toBeVisible()
    await expect(messages.getByRole('alert')).toHaveCount(0)
  }
  await context.close()
})

test("a refused action says to check whether it went through, and a read refused every time says to check the device's time", async ({
  browser,
}) => {
  deliver({ to: 'bob', subject: 'Refused avocet', body: '<p>x</p>' })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_B)
  await expect(page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)
  const messages = page.getByRole('region', { name: 'Messages' })
  await expect(
    page.locator('button.message', { hasText: 'Refused avocet' })
  ).toBeVisible()

  // An update is not asked again, as it may have run
  const calls = /\/api\/v\d\/canister\/[^/]+\/call$/
  await page.route(calls, refuseExpiry)
  await messages
    .getByRole('button', { name: 'Star Refused avocet', exact: true })
    .click()
  await expect(messages.getByRole('alert')).toHaveText(
    'The connection to the mail server was interrupted. Check whether this went through before trying again.'
  )
  await page.unroute(calls)

  // A read refused however often it is signed anew
  const lists = (route: Route) =>
    callsTo(route.request(), 'mail_list')
      ? refuseExpiry(route)
      : route.fallback()
  await page.route('**/api/*/canister/*/*', lists)
  await refreshList(page)
  await expect(messages.getByRole('alert')).toHaveText(
    "The mail server refuses this device's time. Check that its date and time are set automatically, then reload this page."
  )
  await page.unroute('**/api/*/canister/*/*', lists)
  await refreshList(page)
  await expect(messages.getByRole('alert')).toHaveCount(0)
  await context.close()
})

test('a list read under way when a phone slept is sent again when it wakes, and signed anew', async ({
  browser,
}) => {
  // The agent's default backoff reads the time through this getter, so the
  // test can move its clock alone. Without it the test would pass unfixed.
  const backoff = path.join(
    path.dirname(fileURLToPath(import.meta.url)),
    '../node_modules/@icp-sdk/core/lib/esm/agent/polling/backoff.js'
  )
  expect(readFileSync(backoff, 'utf8')).toMatch(
    /get ellapsedTimeInMsec\(\) \{\s*return this\.#date\.now\(\)/
  )
  const { context, page } = await signedIn(browser, USER_B)
  await expect(page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)
  await page.evaluate(() => {
    // The agent's backoff, alone, finds 16 minutes passed since its request
    // began, as after a sleep: the rest of the page keeps the real time
    const now = Date.now.bind(Date)
    ;(window as unknown as { realNow: () => number }).realNow = now
    Date.now = () =>
      /ellapsedTimeInMsec/.test(new Error().stack ?? '')
        ? now() + 16 * 60_000
        : now()
    // Any error shown, even one a later refresh clears
    const seen = window as unknown as { alerted: boolean }
    seen.alerted = document.querySelector('[role=alert]') !== null
    new MutationObserver(() => {
      if (document.querySelector('[role=alert]')) seen.alerted = true
    }).observe(document.body, {
      subtree: true,
      childList: true,
      characterData: true,
      attributes: true,
    })
  })
  // The list read does not get through. Sent again on waking, it is refused
  // for its expiry, which passed during the sleep; signed anew, it is read.
  let tries = 0
  const wakes = async (route: Route) => {
    if (!callsTo(route.request(), 'mail_list') || tries === 2)
      return route.fallback()
    tries += 1
    if (tries === 1) return route.abort('failed')
    // Woken: the real time again, for every caller
    await page.evaluate(() => {
      Date.now = (window as unknown as { realNow: () => number }).realNow
    })
    return refuseExpiry(route)
  }
  await page.route('**/api/*/canister/*/*', wakes)
  deliver({ to: 'bob', subject: 'Woken curlew', body: '<p>x</p>' })
  await waitDrained()
  await refreshList(page)
  await expect(
    page.locator('button.message', { hasText: 'Woken curlew' })
  ).toBeVisible({ timeout: 10_000 })
  expect(tries).toBe(2)
  expect(
    await page.evaluate(
      () => (window as unknown as { alerted: boolean }).alerted
    )
  ).toBe(false)
  await page.unroute('**/api/*/canister/*/*', wakes)
  await context.close()
})

test('a draft kept over a new sign-in is sent from the mailbox it was started in', async ({
  browser,
}) => {
  joinTeam(USER_D)
  const { context, page } = await signedIn(browser, USER_D)
  await expect(page.getByTestId('address')).toHaveText(`team@${DOMAIN}`)
  await compose(page, 'Bound tern')
  await endSignIn(page)
  // A mailbox that sorts first
  backend(
    'admin_create_mailbox',
    '(record { local = "aardvark"; quota_bytes = null; first_member = null })'
  )
  const member = `("aardvark", principal "${principalOf(USER_D)}"`
  backend('admin_add_member', `${member}, null)`)
  try {
    // The new sign-in shows the mailbox open before it; another one is
    // opened, the draft stays from team
    await page.evaluate(() => window.localStorage.clear())
    await signInAgain(page, USER_D)
    await expect(page.getByTestId('address')).toHaveText(`team@${DOMAIN}`)
    await chooseMailbox(page, 'aardvark')
    await expect(page.getByTestId('address')).toHaveText(`aardvark@${DOMAIN}`)
    await expect(page.getByLabel('Subject')).toHaveValue('Bound tern')
    await expect(page.getByLabel('From')).toHaveValue('team')
    await send(page)
    await expect(page.getByRole('dialog')).toHaveCount(0)
    // The Sent folder it was sent from opens from the note
    await viewSent(page)
    await expect(page.getByTestId('address')).toHaveText(`team@${DOMAIN}`)
    await expect(page.getByRole('button', { name: /Bound tern/ })).toBeVisible()
    const user = await asUser(USER_D, env.url, env.backend)
    const sent = async (local: string) =>
      (
        await user.mail_outbox_list(local, { cursor: [], limit: 10n })
      ).items.map((item) => item.subject)
    expect(await sent('team')).toContain('Bound tern')
    expect(await sent('aardvark')).not.toContain('Bound tern')
  } finally {
    // The other tests see team as this user's first mailbox
    backend('admin_remove_member', `${member})`)
    await context.close()
  }
})

test('an ended sign-in returns to the sign-in page, keeping the draft for the same user only', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_B)
  const end = () => endSignIn(page)
  const signInAs = (seed: string) => signInAgain(page, seed)

  await page.getByRole('button', { name: 'Compose' }).click()
  await page.getByLabel('Subject').fill('Kept heron')
  await page.getByRole('textbox', { name: 'Message' }).fill('Half written')
  await page.getByLabel('Attachments').setInputFiles({
    name: 'notes.txt',
    mimeType: 'text/plain',
    buffer: Buffer.from('x'),
  })
  await end()
  // The page's other status, the update banner's, is empty
  const ended = page.getByRole('status').filter({ hasText: /./ })
  await expect(ended).toContainText(
    'Your sign-in has ended. Please sign in again.'
  )
  await expect(ended).toContainText('Your unsent message reopens')
  await expect(page.getByTestId('address')).toHaveCount(0)
  await expect(page.getByRole('dialog')).toHaveCount(0)

  await signInAs(USER_B)
  await expect(page.getByTestId('address')).toHaveText(`bob@${DOMAIN}`)
  await expect(page.getByLabel('Subject')).toHaveValue('Kept heron')
  await expect(page.getByRole('textbox', { name: 'Message' })).toHaveValue(
    'Half written'
  )
  await expect(page.getByTestId('attached')).toHaveText(
    'Attached: notes.txt (1 KB)'
  )

  await end()
  await signInAs(USER_A)
  await expect(page.getByTestId('address')).toHaveText(`alice@${DOMAIN}`)
  await expect(page.getByRole('dialog')).toHaveCount(0)
  await context.close()
})

// Holds the answer of each sign-in from now on: answer(n) lets the n-th
// through, and ends once the page has had time to show it
async function holdSignIns(page: Page) {
  const held: { request: Request; release: () => void }[] = []
  await page.route('**/api/*/canister/*/*', async (route) => {
    const request = route.request()
    if (!callsTo(request, 'mail_me')) return route.fallback()
    await new Promise<void>((resolve) =>
      held.push({ request, release: resolve })
    )
    await route.continue()
  })
  return {
    sent: (count: number) => expect.poll(() => held.length).toBe(count),
    answer: async (n: number) => {
      const { request, release } = held[n - 1]
      const answered = page.waitForEvent(
        'requestfinished',
        (r) => r === request
      )
      release()
      await answered
      await page.waitForTimeout(1_000)
    },
  }
}

test('a sign-in answered after a sign-out does not bring the mailbox back', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  const address = page.getByTestId('address')
  await expect(address).toHaveText(`alice@${DOMAIN}`)
  await signOut(page)

  // Sign in is clicked twice, and the second is answered first
  const signIns = await holdSignIns(page)
  await signInAgain(page, USER_A)
  await signIns.sent(1)
  await signInAgain(page, USER_A)
  await signIns.sent(2)
  await signIns.answer(2)
  await expect(address).toHaveText(`alice@${DOMAIN}`)
  // The first, still waiting, does not show as a change under way here
  await expect(page.getByTestId('busy-bar')).toHaveCount(0)
  await signOut(page)

  await signIns.answer(1)
  await expect(address).toHaveCount(0)
  await expect(
    page.getByRole('button', { name: 'Sign in with Internet Identity' })
  ).toBeVisible()
  await context.close()
})

test('a draft stays with its writer when a replaced sign-in is answered', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_B)
  await page.getByRole('button', { name: 'Compose' }).click()
  await page.getByLabel('Subject').fill('Private heron')
  await endSignIn(page)

  // The writer clicks Sign in twice, and only the first is answered
  const signIns = await holdSignIns(page)
  await signInAgain(page, USER_B)
  await signIns.sent(1)
  await signInAgain(page, USER_B)
  await signIns.sent(2)
  await signIns.answer(1)

  // Someone else signs in on the same page
  await signInAgain(page, USER_A)
  await signIns.sent(3)
  await signIns.answer(3)
  await expect(page.getByTestId('address')).toHaveText(`alice@${DOMAIN}`)
  await expect(page.getByRole('dialog')).toHaveCount(0)
  await context.close()
})

// All the frame's sandbox allows: a link to open in a new tab
const SANDBOX = 'allow-popups allow-popups-to-escape-sandbox'

const XSS: string[] = [
  `<script>top.__xss=1;parent.__xss=1</script>`,
  `<img src=x onerror="top.__xss=1">`,
  `<svg onload="top.__xss=1"></svg>`,
  `<body onload="top.__xss=1">`,
  `<iframe src="javascript:top.__xss=1"></iframe>`,
  `<iframe srcdoc="<script>top.__xss=1</script>"></iframe>`,
  `<a id=x href="javascript:top.__xss=1">click</a><script>x.click()</script>`,
  `<meta http-equiv=refresh content="0;url=http://evil.test/nav">`,
  `<img src="http://evil.test/pixel.png">`,
  `<link rel=stylesheet href="http://evil.test/s.css">`,
  `<style>@import 'http://evil.test/i.css'; body{background:url(http://evil.test/bg.png)}</style>`,
  `<form action="http://evil.test/f"><input autofocus onfocus="top.__xss=1"></form>`,
  `<object data="http://evil.test/o"></object><embed src="http://evil.test/e">`,
  `<video src="http://evil.test/v" autoplay onerror="top.__xss=1"></video>`,
  `<base href="http://evil.test/"><img src="relative.png">`,
  `</iframe><script>top.__xss=1</script>`,
  `"><script>top.__xss=1</script>`,
  `<math><mtext><table><mglyph><style><!--</style><img title="--&gt;&lt;img src=1 onerror=top.__xss=1&gt;">`,
  `<meta http-equiv="Content-Security-Policy" content="default-src *"><img src="http://evil.test/after-meta.png">`,
  `<img src="cid:&quot;&gt;&lt;script&gt;top.__xss=1&lt;/script&gt;">`,
  `<details open ontoggle="top.__xss=1">x</details>`,
]

for (const bypassCSP of [false, true]) {
  const label = bypassCSP
    ? "with the page's CSP bypassed, by the sandbox and the message's own policy"
    : 'with the CSP'
  test(`hostile HTML executes nothing, ${label}`, async ({ browser }) => {
    test.setTimeout(420_000)
    const { context, page } = await signedIn(browser, USER_B, { bypassCSP })
    const dialogs: string[] = []
    const external: string[] = []
    page.on('dialog', async (d) => {
      dialogs.push(d.message())
      await d.dismiss()
    })
    page.on('request', (r) => {
      // The hidden copy a message is measured on is of the page's origin, and
      // with the page's policy bypassed, its own is bypassed too: it relies on
      // that policy as the shown frame does in engines that keep a sandboxed
      // frame in the page's process. With the policy, it loads nothing.
      if (bypassCSP && r.frame().name() === 'measure') return
      if (/^https?:/.test(r.url()) && !r.url().startsWith(env.url))
        external.push(r.url())
    })
    // Chrome can report a load and then block it: only what the CSP stopped is not a leak
    page.on('requestfailed', (r) => {
      if (r.failure()?.errorText !== 'csp') return
      const attempt = external.indexOf(r.url())
      if (attempt >= 0) external.splice(attempt, 1)
    })

    const tag = bypassCSP ? 'bypass' : 'strict'
    XSS.forEach((payload, index) => {
      deliver({
        to: 'bob',
        subject: `Corpus ${tag}${index}`,
        body: `<p id="shown">visible${tag}${index}</p>${payload}`,
      })
    })
    await waitDrained()

    for (let index = 0; index < XSS.length; index += 1) {
      await page.getByLabel('Search mail').fill(`${tag}${index}`)
      await page.getByLabel('Search mail').press('Enter')
      // By its subject: until the search returns, the list still shows the last result
      await page
        .locator('button.message', { hasText: `Corpus ${tag}${index}` })
        .click()
      await expect(page.getByTestId('subject')).toHaveText(
        `Corpus ${tag}${index}`
      )
      await expect(page.locator('iframe.body')).toHaveAttribute(
        'sandbox',
        SANDBOX
      )
      await page.waitForTimeout(300)
      expect(
        await page.evaluate(
          () => (window as unknown as { __xss?: number }).__xss
        ),
        XSS[index]
      ).toBeUndefined()
      expect(page.url().startsWith(env.url), XSS[index]).toBe(true)
    }

    expect(dialogs).toEqual([])
    // Nothing in the corpus opened a tab by itself
    expect(context.pages()).toHaveLength(1)
    if (bypassCSP) {
      // Proves the listener works: with the page's policy bypassed, this one goes out
      const control = 'http://evil.test/control.png'
      await page.evaluate((url) => {
        new Image().src = url
      }, control)
      await expect.poll(() => external).toEqual([control])
    } else {
      expect(external).toEqual([])
    }
    await context.close()
  })
}

test('hostile headers and file names stay text', async ({ browser }) => {
  const payload = `<img src=x onerror=top.__xss=1>`
  deliver({
    to: 'bob',
    subject: `Header ${payload} pelican`,
    body: `plain ${payload} pelican`,
    contentType: 'text/plain; charset=utf-8',
  })
  deliver({
    to: 'bob',
    subject: 'Name toucan',
    from: `"${payload}" <a@sender.example>`,
    body: '<p>x</p>',
  })
  // A mark that reverses what follows, U+202E: the file would read as
  // "invoiceexe.pdf", and the sender as a bank's address
  deliver({
    to: 'bob',
    subject: '=?UTF-8?Q?Turned_=E2=80=AEnibor?=',
    from: '=?UTF-8?Q?Bank_=E2=80=AE=3Eelpmaxe.knab=40ofni=3C?= <a@sender.example>',
    contentType: 'multipart/mixed; boundary=b',
    body:
      `--b\r\nContent-Type: text/plain\r\n\r\nhello\r\n` +
      `--b\r\nContent-Type: application/octet-stream\r\nContent-Disposition: attachment; filename*=UTF-8''invoice%E2%80%AEfdp.exe\r\n\r\nx\r\n--b--\r\n`,
  })
  // No From, so the list shows the envelope's sender, with the mark in it
  deliver({
    to: 'bob',
    subject: 'Enveloped swan',
    from: '',
    envelopeUser: 'in\u202Evoice',
    body: '<p>x</p>',
  })
  const attachment =
    `--b\r\nContent-Type: text/plain\r\n\r\nhello\r\n` +
    `--b\r\nContent-Type: text/html; name="x.html"\r\nContent-Disposition: attachment; filename="<img src=x onerror=top.__xss=1>.html"\r\n\r\n<script>top.__xss=1</script>\r\n--b--\r\n`
  deliver({
    to: 'bob',
    subject: 'File heron',
    contentType: 'multipart/mixed; boundary=b',
    body: attachment,
  })
  await waitDrained()

  const { context, page } = await signedIn(browser, USER_B)
  // The reversing mark shows as U+FFFD in the list, the reader and the file's name
  await page.getByLabel('Search mail').fill('Turned')
  await page.getByLabel('Search mail').press('Enter')
  const turned = page.locator('button.message', { hasText: 'Turned' })
  await expect(turned).toHaveText(/Turned \uFFFDnibor/)
  await expect(turned).toHaveText(/Bank \uFFFD>elpmaxe\.knab@ofni</)
  await turned.click()
  await expect(page.getByTestId('subject')).toHaveText('Turned \uFFFDnibor')
  await expect(
    reader(page).getByRole('button', { name: /^invoice\uFFFDfdp\.exe/ })
  ).toBeVisible()
  await page.getByLabel('Search mail').fill('swan')
  await page.getByLabel('Search mail').press('Enter')
  await expect(
    page.locator('button.message', { hasText: 'swan' }).locator('.who')
  ).toHaveText('in\uFFFDvoice@sender.example')
  for (const word of ['pelican', 'toucan', 'heron']) {
    await page.getByLabel('Search mail').fill(word)
    await page.getByLabel('Search mail').press('Enter')
    await page.locator('button.message', { hasText: word }).first().click()
    await expect(page.getByTestId('subject')).toBeVisible()
    await page.waitForTimeout(300)
  }
  await page.getByRole('button', { name: /onerror/ }).waitFor()
  const saved = await download(page, /onerror/)
  expect(saved.toString()).toContain('<script>')
  expect(
    await page.evaluate(() => (window as unknown as { __xss?: number }).__xss)
  ).toBeUndefined()
  await context.close()
})

test('a 1.4 MB attachment survives receiving and sending, by hash', async ({
  browser,
}) => {
  test.setTimeout(240_000)
  const content = Buffer.alloc(1_400_000)
  for (let i = 0; i < content.length; i += 1)
    content[i] = (i * 37 + (i >> 8)) & 255
  const expected = sha256(content)

  const base64Lines = content.toString('base64').replace(/(.{76})/g, '$1\r\n')
  deliver({
    subject: 'Large capybara',
    contentType: 'multipart/mixed; boundary=b',
    body:
      `--b\r\nContent-Type: text/plain\r\n\r\nsee attached\r\n` +
      `--b\r\nContent-Type: application/octet-stream\r\nContent-Transfer-Encoding: base64\r\n` +
      `Content-Disposition: attachment; filename="big.bin"\r\n\r\n${base64Lines}\r\n--b--\r\n`,
  })
  await waitDrained()

  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'capybara')
  const received = await download(page, /big\.bin/)
  expect(sha256(received)).toBe(expected)

  stub('stub_reset')
  await compose(page, 'Sending the file')
  await page
    .getByRole('textbox', { name: 'Message', exact: true })
    .fill('<b>not markup</b>\nline two')
  await page.getByRole('dialog').getByLabel('Attachments').setInputFiles({
    name: 'up.bin',
    mimeType: 'application/octet-stream',
    buffer: content,
  })
  await send(page)

  await page.getByRole('button', { name: 'Sent', exact: true }).click()
  await page.getByRole('button', { name: /Sending the file/ }).click()
  await expect(page.getByTestId('outbox-state')).toHaveText(
    'Accepted for delivery',
    { timeout: 60_000 }
  )

  const stats = stub('stub_stats')
  expect(/last_attachment = "([^"]*)"/.exec(stats)?.[1]).toBe(
    content.toString('base64')
  )
  expect(/last_from = "([^"]*)"/.exec(stats)?.[1]).toBe('alice')
  expect(stats).toMatch(/max_sends_per_key = 1\b/)

  const sent = await download(page, /up\.bin/)
  expect(sha256(sent)).toBe(expected)
  await context.close()
})

test('shows an unknown outcome and warns before sending again', async ({
  browser,
}) => {
  stub('stub_reset')
  stub('stub_set_mode', '("unknown")')
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Doubtful message')
  await send(page)
  await page.getByRole('button', { name: 'Sent', exact: true }).click()
  await page.getByRole('button', { name: /Doubtful message/ }).click()
  await expect(page.getByTestId('outbox-state')).toHaveText('Outcome unknown', {
    timeout: 60_000,
  })

  stub('stub_set_mode', '("sent")')
  let warning = ''
  page.once('dialog', async (dialog) => {
    warning = dialog.message()
    await dialog.accept()
  })
  await page.getByRole('button', { name: 'Send again' }).click()
  await expect.poll(() => warning).toContain('twice')
  // The pane closes when the resend returns; opening it sooner would be undone
  await expect(
    page.getByText('Select a message to see its status.')
  ).toBeVisible()
  await page.getByRole('button', { name: /Doubtful message/ }).click()
  await expect(page.getByTestId('outbox-state')).toHaveText(
    'Accepted for delivery',
    { timeout: 60_000 }
  )
  await context.close()
})

test('shows mail the gateway refused, with its reason, and sends it again', async ({
  browser,
}) => {
  stub('stub_reset')
  stub('stub_set_mode', '("rejected")')
  const { context, page } = await signedIn(browser, USER_A)
  page.on('dialog', (dialog) => dialog.accept())
  await compose(page, 'Refused message')
  await send(page)
  await page.getByRole('button', { name: 'Sent', exact: true }).click()
  await page.getByRole('button', { name: /Refused message/ }).click()
  await expect(page.getByTestId('outbox-state')).toHaveText('Not sent', {
    timeout: 60_000,
  })
  await expect(page.getByText('HTTP 400: bad request')).toBeVisible()

  stub('stub_set_mode', '("sent")')
  await page.getByRole('button', { name: 'Send again' }).click()
  await expect(
    page.getByText('Select a message to see its status.')
  ).toBeVisible()
  await page.getByRole('button', { name: /Refused message/ }).click()
  await expect(page.getByTestId('outbox-state')).toHaveText(
    'Accepted for delivery',
    { timeout: 60_000 }
  )
  await context.close()
})

test('shows why mail waits, and which recipients it did not reach', async ({
  browser,
}) => {
  stub('stub_reset')
  stub('stub_set_mode', '("later")')
  // Tried again after 2 seconds at first
  backend(
    'dev_outbox_later',
    '(2_000_000_000 : nat64, 2_000_000_000 : nat64, 259_200_000_000_000 : nat64)'
  )
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Patient message')
  // The same address twice counts once, and these two are not the same one
  const dialog = page.getByRole('dialog')
  const first = await dialog.getByLabel('To', { exact: true }).inputValue()
  const [upper, lower] = ['Ä@example.org', 'ä@example.org']
  await dialog
    .getByLabel('Cc', { exact: true })
    .fill([first.toUpperCase(), upper, lower].join(', '))
  await send(page)
  await page.getByRole('button', { name: 'Sent', exact: true }).click()
  await page.getByRole('button', { name: /Patient message/ }).click()
  await expect(page.getByText('the domain is not ready')).toBeVisible({
    timeout: 60_000,
  })
  await expect(page.getByTestId('outbox-state')).toHaveText('Waiting to send')
  await expect(page.getByText(/tried again by itself, next at/)).toBeVisible()

  stub('stub_set_mode', '("sent")')
  await expect(page.getByTestId('outbox-state')).toHaveText(
    'Accepted for delivery',
    { timeout: 60_000 }
  )
  await expect(page.getByText(/Delivery itself is not reported/)).toBeVisible()

  // Then the bridge learns that nobody has the address
  const stats = stub('stub_stats')
  const [, key] = stats.match(/last_key = "([^"]+)"/)!
  const [, to] = stats.match(/last_to = vec \{\s*"([^"]+)"/)!
  const bounce = (...recipients: string[]) => {
    const named = recipients.map((address) => `"${address}"`).join('; ')
    const reported = stub(
      'stub_report',
      `(principal "${env.backend}", vec { record { outboxId = "${key}"; kind = "bounced"; recipients = vec { ${named} }; reason = "no such mailbox"; at_ns = 1 : nat64 } })`
    )
    expect(reported).toContain('("")')
  }
  bounce(to, upper)
  await expect(page.getByTestId('outbox-state')).toHaveText(
    'Not delivered to everyone',
    { timeout: 60_000 }
  )
  bounce(lower)
  await expect(page.getByTestId('outbox-state')).toHaveText('Not delivered', {
    timeout: 60_000,
  })
  await expect(
    page.getByRole('list', { name: 'Delivery problems' })
  ).toContainText(`Could not be delivered to ${to}: no such mailbox`)
  await expect(page.getByText(/Delivery itself is not reported/)).toHaveCount(0)
  await expect(
    page.getByRole('button', { name: /Patient message.*Not delivered/ })
  ).toBeVisible()
  await context.close()
})

// Compose's switch between the text and an HTML email
const formatOption = (dialog: Locator, name: 'Text' | 'HTML email') =>
  dialog.getByRole('radio', { name, exact: true })

test('an HTML file is sent as the message, as it is but for its saved-from mark, after a preview', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Newsletter from a file')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  const html =
    '<html><head><style>.big{color:#123456}' +
    '@media (max-width:620px){.big{font-size:30px}}</style></head>' +
    '<body><p class="big">Countdown started</p>' +
    '<script>parent.__xss = 1</script></body></html>'
  const saved =
    '<!DOCTYPE html>\n' +
    '<!-- saved from url=(0038)https://saved.example/blobs/1234567890 -->\n' +
    html
  await dialog.getByLabel('HTML file').setInputFiles({
    name: 'news.html',
    mimeType: 'text/html',
    buffer: Buffer.from(saved),
  })
  // It becomes the HTML email, shown as its recipients will see it
  await expect(formatOption(dialog, 'HTML email')).toBeChecked()
  await expect(
    dialog.getByRole('button', { name: 'Preview', exact: true })
  ).toHaveAttribute('aria-pressed', 'true')
  await expect(dialog.getByRole('textbox', { name: 'Message' })).toHaveCount(0)
  // The preview is the reader's own frame, with the file's style sheet
  await expect(dialog.locator('iframe.body')).toHaveAttribute(
    'sandbox',
    SANDBOX
  )
  // With its images: the message is the sender's own
  await expect(dialog.locator('iframe.body')).toHaveAttribute(
    'srcdoc',
    /img-src data: https:/
  )
  const preview = dialog.frameLocator('iframe.body').locator('p.big')
  await expect(preview).toHaveText('Countdown started')
  await expect(preview).toHaveCSS('color', 'rgb(18, 52, 86)')
  expect(
    await page.evaluate(() => (window as unknown as { __xss?: number }).__xss)
  ).toBeUndefined()
  // Its source, as the file holds it, out of the preview
  await dialog.getByRole('button', { name: 'Preview', exact: true }).click()
  await expect(
    dialog.getByRole('textbox', { name: 'HTML source', exact: true })
  ).toHaveValue(saved)

  await send(page)
  await expect(dialog).toHaveCount(0)
  expect((await sentMessage('Newsletter from a file'))?.html_body).toBe(
    `<!DOCTYPE html>\n${html}`
  )
  await viewSent(page)
  await page.getByRole('button', { name: /Newsletter from a file/ }).click()
  await expect(page.frameLocator('iframe.body').locator('p.big')).toHaveText(
    'Countdown started'
  )
  await context.close()
})

test('the switch above the message sends the text or the HTML email pasted as its source, and each keeps what it holds', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Pasted newsletter')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  const text = dialog.getByRole('textbox', { name: 'Message', exact: true })
  const source = dialog.getByRole('textbox', {
    name: 'HTML source',
    exact: true,
  })
  const open = dialog.getByRole('button', {
    name: 'Open an HTML file…',
    exact: true,
  })
  // Text at first, with no HTML buttons
  await expect(formatOption(dialog, 'Text')).toBeChecked()
  await expect(open).toHaveCount(0)
  await text.fill('The text, kept aside')
  // Marked, to tell its element from the HTML source's
  await text.evaluate((e) => e.setAttribute('data-was', 'text'))
  // HTML email: its source pasted, its file opened from its own button.
  // With no source yet, nothing is sent or previewed: the text stays aside,
  // not sent as an empty message
  await formatOption(dialog, 'HTML email').check()
  await expect(text).toHaveCount(0)
  await expect(
    dialog.getByRole('button', { name: 'Send', exact: true })
  ).toBeDisabled()
  await expect(
    dialog.getByRole('button', { name: 'Preview', exact: true })
  ).toBeDisabled()
  // A box of its own, with its own undo and selection, not the text's
  await expect(source).not.toHaveAttribute('data-was', 'text')
  await source.fill('  \n ')
  await expect(
    dialog.getByRole('button', { name: 'Send', exact: true })
  ).toBeDisabled()
  // A blank file opened leaves the box shown, to be typed in
  await dialog.getByLabel('HTML file').setInputFiles({
    name: 'blank.html',
    mimeType: 'text/html',
    buffer: Buffer.from(' \n'),
  })
  await expect(source).toHaveValue(' \n')
  await source.pressSequentially('<')
  await expect(source).toBeVisible()
  await expect(source).toBeFocused()
  const html = '<h1 class="news">December news</h1>'
  await source.fill(html)
  const chooser = page.waitForEvent('filechooser')
  await open.click()
  expect((await chooser).isMultiple()).toBe(false)
  await dialog.getByRole('button', { name: 'Preview', exact: true }).click()
  await expect(
    dialog.frameLocator('iframe.body').locator('h1.news')
  ).toHaveText('December news')
  // The text is still there, and the HTML when back
  await formatOption(dialog, 'Text').check()
  await expect(text).toHaveValue('The text, kept aside')
  await formatOption(dialog, 'HTML email').check()
  await dialog.getByRole('button', { name: 'Preview', exact: true }).click()
  await expect(source).toHaveValue(html)
  // The format shown is the one sent
  await send(page)
  await expect(dialog).toHaveCount(0)
  expect((await sentMessage('Pasted newsletter'))?.html_body).toBe(html)
  await context.close()
})

test('only the latest HTML file picked is the message, which stays as it is while one is read', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  // A read of slow.html is held until the test lets it finish
  await page.evaluate(() => {
    const read = File.prototype.arrayBuffer
    let held: (() => void)[] = []
    Object.assign(window, {
      releaseReads: () => {
        held.forEach((release) => release())
        held = []
      },
    })
    File.prototype.arrayBuffer = async function (this: File) {
      if (this.name === 'slow.html')
        await new Promise<void>((resolve) => held.push(resolve))
      return read.call(this)
    }
  })
  const release = () =>
    page.evaluate(() =>
      (window as unknown as { releaseReads: () => void }).releaseReads()
    )
  await compose(page, 'Latest choice')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  const send = dialog.getByRole('button', { name: 'Send', exact: true })
  // The file's text, in the preview
  const shown = dialog.frameLocator('iframe.body').locator('p')
  const pick = (name: string) =>
    dialog.getByLabel('HTML file').setInputFiles({
      name,
      mimeType: 'text/html',
      buffer: Buffer.from(`<p>${name}</p>`),
    })

  // While a file is read, the message stays as it is
  const text = dialog.getByRole('textbox', { name: 'Message', exact: true })
  await pick('slow.html')
  await expect(send).toBeDisabled()
  await expect(text).toHaveAttribute('readonly', '')
  await release()
  await expect(shown).toHaveText('slow.html')
  await expect(send).toBeEnabled()

  // Of two files, the later one
  await pick('slow.html')
  await expect(send).toBeDisabled()
  await pick('fast.html')
  await expect(shown).toHaveText('fast.html')
  await release()
  await page.waitForTimeout(300)
  await expect(shown).toHaveText('fast.html')
  await expect(send).toBeEnabled()
  await context.close()
})

test('an HTML file that is not UTF-8 is refused, not garbled', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Latin-1')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  await dialog.getByLabel('HTML file').setInputFiles({
    name: 'cafe.html',
    mimeType: 'text/html',
    // "café" with the é as one Windows-1252 byte
    buffer: Buffer.from([
      0x3c, 0x70, 0x3e, 0x63, 0x61, 0x66, 0xe9, 0x3c, 0x2f, 0x70, 0x3e,
    ]),
  })
  await expect(dialog.getByRole('alert')).toContainText(
    'cafe.html is not UTF-8'
  )
  await expect(formatOption(dialog, 'Text')).toBeChecked()
  // Writing the message instead puts it away
  await dialog
    .getByRole('textbox', { name: 'Message', exact: true })
    .fill('Plain after all')
  await expect(dialog.getByRole('alert')).toHaveCount(0)
  await context.close()
})

test('the size counts as the canister does: a quote in an HTML file twice', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Quotes')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  // 1.1 MB on disk, 2.2 MB once its quotes are escaped
  await dialog.getByLabel('HTML file').setInputFiles({
    name: 'quotes.html',
    mimeType: 'text/html',
    buffer: Buffer.from(`<p>${'"'.repeat(1_100_000)}</p>`),
  })
  await expect(formatOption(dialog, 'HTML email')).toBeChecked()
  await expect(dialog.getByRole('alert')).toContainText('too large to send')
  await expect(
    dialog.getByRole('button', { name: 'Send', exact: true })
  ).toBeDisabled()
  await context.close()
})

test("picking an HTML file leaves a send's error in place", async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Too many')
  const dialog = page.getByRole('dialog', { name: 'New message' })
  await dialog
    .getByLabel('Bcc', { exact: true })
    .fill(Array.from({ length: 51 }, (_, i) => `r${i}@example.org`).join(', '))
  await send(page)
  const refused = dialog.getByRole('alert')
  await expect(refused).toContainText('too many recipients')
  await dialog.getByLabel('HTML file').setInputFiles({
    name: 'news.html',
    mimeType: 'text/html',
    buffer: Buffer.from('<p>news</p>'),
  })
  await expect(formatOption(dialog, 'HTML email')).toBeChecked()
  await expect(refused).toContainText('too many recipients')
  await context.close()
})

// The size is checked when the file is picked, before anything is sent. An
// attachment stops the send; an HTML file is not read, and the message stays
// the text.
for (const [label, name] of [
  ['Attachments', 'x.bin'],
  ['HTML file', 'huge.html'],
]) {
  test(`refuses an oversize file before sending, as ${label}`, async ({
    browser,
  }) => {
    const { context, page } = await signedIn(browser, USER_A)
    await page.getByRole('button', { name: 'Compose' }).click()
    await page
      .getByRole('dialog')
      .getByLabel(label, { exact: true })
      .setInputFiles({
        name,
        mimeType: 'application/octet-stream',
        buffer: Buffer.alloc(2_000_000, 'x'),
      })
    await expect(page.getByRole('alert')).toContainText(
      label === 'Attachments' ? 'too large' : 'huge.html is too large'
    )
    if (label === 'Attachments')
      await expect(
        page.getByRole('button', { name: 'Send', exact: true })
      ).toBeDisabled()
    else
      await expect(
        page.getByRole('textbox', { name: 'Message', exact: true })
      ).toBeVisible()
    await context.close()
  })
}

test('sends to every Cc and Bcc address, however they are separated', async ({
  browser,
}) => {
  const { context, page } = await signedIn(browser, USER_A)
  await compose(page, 'Many readers')
  await page
    .getByLabel('Cc', { exact: true })
    .fill('a@example.org, b@example.org;c@example.org')
  await page
    .getByLabel('Bcc', { exact: true })
    .fill(' d@example.org \n e@example.org ')
  await send(page)
  await expect(page.getByRole('dialog', { name: 'New message' })).toHaveCount(0)
  const alice = await asAlice()
  const { items } = await alice.mail_outbox_list('alice', {
    cursor: [],
    limit: 1n,
  })
  expect(items[0].subject).toBe('Many readers')
  expect(items[0].to).toEqual(['friend@example.org'])
  expect(items[0].cc).toEqual([
    'a@example.org',
    'b@example.org',
    'c@example.org',
  ])
  expect(items[0].bcc).toEqual(['d@example.org', 'e@example.org'])
  await context.close()
})

test('a reply goes to the sender and quotes the message', async ({
  browser,
}) => {
  deliver({
    subject: 'Question about an emu',
    body: 'Is the emu well?\r\nIt looked tired.\r\n',
    contentType: 'text/plain; charset=utf-8',
    from: 'Erin <erin@sender.example>',
  })
  deliver({
    subject: 'Re: Emu follow-up',
    body: 'Still asking.\r\n',
    contentType: 'text/plain; charset=utf-8',
  })
  await waitDrained()
  const { context, page } = await signedIn(browser, USER_A)
  await openMail(page, 'tired')
  await page.getByRole('button', { name: 'Reply' }).click()
  const compose = page.getByRole('dialog', { name: 'New message' })
  await expect(compose.getByLabel('To', { exact: true })).toHaveValue(
    'erin@sender.example'
  )
  await expect(compose.getByLabel('Subject')).toHaveValue(
    'Re: Question about an emu'
  )
  await expect(compose.getByLabel('Message')).toHaveValue(
    /> Is the emu well\?\n> It looked tired\./
  )
  await compose.getByRole('button', { name: 'Close' }).click()

  // A subject that starts with Re: keeps a single one
  await openMail(page, 'Still asking')
  await page.getByRole('button', { name: 'Reply' }).click()
  await expect(compose.getByLabel('Subject')).toHaveValue('Re: Emu follow-up')
  await context.close()
})
