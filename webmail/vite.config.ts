import { readFileSync } from 'node:fs'
import path from 'node:path'

import react from '@vitejs/plugin-react'
import { defineConfig, loadEnv, type Plugin } from 'vite'

import {
  checkSettings,
  loadBrand,
  settingsJson,
  TYPES,
} from './brand/brand.mjs'

// The build is generic: a deployment adds its settings with brand/brand.mjs.
// Only the dev server applies them itself, from WEBMAIL_BACKEND, WEBMAIL_NETWORK,
// WEBMAIL_ORIGIN and WEBMAIL_BRAND (a brand folder, relative to webmail/), set
// in the shell or in webmail/.env.local.
function devSettings(env: Record<string, string>): Plugin {
  return {
    name: 'dev-settings',
    apply: 'serve',
    configureServer(server) {
      const loaded = loadBrand(env.WEBMAIL_BRAND || undefined)
      const settings = checkSettings({
        backend: env.WEBMAIL_BACKEND,
        network: env.WEBMAIL_NETWORK || 'local',
        origin: env.WEBMAIL_ORIGIN || undefined,
      })
      const files = new Map(loaded.outputs)
      files.set('settings.json', settingsJson(loaded, settings))
      server.middlewares.use((request, response, next) => {
        const file = (request.url ?? '').split('?')[0].slice(1)
        const content = files.get(file)
        if (content === undefined) return next()
        response.setHeader(
          'Content-Type',
          TYPES[path.extname(file).toLowerCase()] ?? 'text/css'
        )
        response.end(content)
      })
    },
  }
}

export const { version } = JSON.parse(
  readFileSync(new URL('package.json', import.meta.url), 'utf8')
)

export default defineConfig(({ mode, command }) => ({
  plugins: [react(), devSettings(loadEnv(mode, process.cwd(), 'WEBMAIL_'))],
  // The release, shown in the account menu. The dev server runs none, so it
  // shows no notice of a newer one
  define: {
    __WEBMAIL_VERSION__: JSON.stringify(
      command === 'serve' ? `${version}-dev` : version
    ),
  },
  build: { chunkSizeWarningLimit: 1500 },
}))
