// The webmail as one wasm answers as the asset canister does, for the same
// build and settings: every file, with the headers that make the page safe.
// What only the wasm does is in test/canister/test_webmail_canister.py, and
// the sign-in on it in signin.spec.ts.

import { readdirSync } from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

import { expect, test } from '@playwright/test'
import { env } from './local'

const real = fileURLToPath(new URL('../../build/webmail-real', import.meta.url))

// The headers a deployment relies on
const HEADERS = [
  'access-control-allow-origin',
  'cache-control',
  'content-security-policy',
  'cross-origin-opener-policy',
  'permissions-policy',
  'referrer-policy',
  'strict-transport-security',
  'x-content-type-options',
  'x-frame-options',
  'x-xss-protection',
]

const withoutHashes = (text: string) => text.replace(/\?v=[0-9a-f]{16}/g, '')

test('it answers as the asset canister does', async ({ request }) => {
  const files = readdirSync(real, { recursive: true, withFileTypes: true })
    .filter((entry) => entry.isFile())
    .map((entry) =>
      path.relative(real, path.join(entry.parentPath, entry.name))
    )
    .filter(
      (file) => !/(^|\/)(\.ic-assets\.json5|\._.*|\.brand-output)$/.test(file)
    )
  expect(files.length).toBeGreaterThan(8)
  for (const file of ['', ...files]) {
    const [asset, wasm] = await Promise.all(
      [env.real_url, env.wasm_url].map((url) => request.get(`${url}/${file}`))
    )
    expect(wasm.status(), file).toBe(200)
    const type = (response: typeof wasm) =>
      response.headers()['content-type'].split(';')[0]
    // An icon that is a PNG says so; the asset canister goes by the name
    if (file !== 'favicon.ico') expect(type(wasm), file).toBe(type(asset))
    if (file === 'settings.json')
      expect(JSON.parse(withoutHashes(await wasm.text()))).toEqual(
        await asset.json()
      )
    else if (file === 'brand.css')
      expect(withoutHashes(await wasm.text())).toBe(await asset.text())
    else expect((await wasm.body()).equals(await asset.body()), file).toBe(true)
    // The look's files are stricter, and a browser may keep them for a week
    const own = /^(brand\/|favicon\.ico|apple-touch-icon\.png)/.test(file)
    for (const name of HEADERS) {
      if (own && /^(cache-control|content-security-policy)$/.test(name))
        continue
      expect(wasm.headers()[name], `${name} of ${file}`).toBe(
        asset.headers()[name]
      )
    }
  }
})
