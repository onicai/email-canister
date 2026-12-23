import { defineConfig, mergeConfig, type Plugin } from 'vite'

import base, { version } from './vite.config.ts'

// `npm run dev:mock`: the dev server with the fake backend and sign-in of
// mock/mock.ts, to look at the webmail without a replica, as for screenshots.
// Only vite.mock.config.ts brings in mock/, and it refuses to build, so the
// mock never reaches the built webmail.

// Hands the module `file` the mock's export `name` in place of its own
function useMock(file: string, name: string, own: string): Plugin {
  return {
    name: `mock-${name}`,
    apply: 'serve',
    enforce: 'pre',
    transform(code, id) {
      if (!id.endsWith(file)) return
      if (!code.includes(own))
        throw new Error(`dev:mock: ${file} no longer has "${own}"`)
      return (
        code.replace(
          own,
          own.replace(/^export /, '').replace(name, `real_${name}`)
        ) + `\nexport { ${name} } from '/mock/mock.ts'\n`
      )
    },
  }
}

export default defineConfig((env) => {
  if (env.command !== 'serve')
    throw new Error('vite.mock.config.ts is for the dev server only')
  // The dev server's settings need a backend; the mock answers in its place
  process.env.WEBMAIL_BACKEND = 'aaaaa-aa'
  process.env.WEBMAIL_NETWORK = 'local'
  process.env.WEBMAIL_ORIGIN = ''
  return mergeConfig(base(env), {
    // A release's, so that the mock can show the notice of a newer one
    define: { __WEBMAIL_VERSION__: JSON.stringify(version) },
    plugins: [
      useMock('/src/api.ts', 'createBackend', 'export function createBackend('),
      useMock(
        '/src/auth.ts',
        'createSession',
        'export async function createSession('
      ),
    ],
  })
})
