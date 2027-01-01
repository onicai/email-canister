// What an AI agent reads of a mail leaves out what the mail's styles hide, and
// so has to know which elements the webmail keeps, with their styles
// (src/ingest/readable.cpp). Needs no page.

import { readFileSync } from 'node:fs'
import { expect, test } from '@playwright/test'

const root = new URL('../../', import.meta.url)
const read = (path: string) => readFileSync(new URL(path, root), 'utf8')
const names = (list: string | undefined) =>
  [...(list ?? '').matchAll(/["']([\w-]+)["']/g)].map((name) => name[1])

const sanitizer = read('webmail/node_modules/dompurify/dist/purify.es.mjs')
const reader = read('src/ingest/readable.cpp')
const kept = names(/const html\$1 = freeze\(\[([^\]]*)\]/.exec(sanitizer)?.[1])

test("the agent's text knows the elements that the sanitizer keeps", () => {
  expect(kept.length).toBeGreaterThan(100)
  const known = names(/Names k_kept\[\] = \{([^}]*)\}/.exec(reader)?.[1])
  // The webmail forbids a template (ALLOW_LIST in webmail/src/mime.ts)
  expect(known).toEqual(kept.filter((name) => name !== 'template').sort())
})

test('and those that it leaves out with all that is in them', () => {
  const dropped = names(
    /DEFAULT_FORBID_CONTENTS = addToSet\(\{\}, \[([^\]]*)\]/.exec(
      sanitizer
    )?.[1]
  ).filter((name) => name === 'template' || !kept.includes(name))
  expect(dropped.length).toBeGreaterThan(10)
  const known = names(/Names k_no_content\[\] = \{([^}]*)\}/.exec(reader)?.[1])
  // A drawing or a formula is made its text before the sanitizer sees it
  const text = ['svg', 'math']
  expect(known).toEqual(
    expect.arrayContaining(dropped.filter((name) => !text.includes(name)))
  )
})
