import { StrictMode, useEffect } from 'react'
import { createRoot } from 'react-dom/client'

import { App } from './App'
import { IconButton } from './Buttons'
import './claim' // takes the code of a one-time link out of the address
import {
  fetchSettings,
  loadSettings,
  settings,
  settingsText,
  type Brand,
} from './settings'
import { startTheme } from './theme'
import { fetchPage, reload, UpdateBanner } from './Update'
import './styles.css'

// The generic build, deployed without brand/brand.mjs: say so, rather than
// failing on the first call
function NotConfigured() {
  return (
    <main className="centered">
      <div className="card">
        <h1>This webmail is not configured</h1>
        <p>
          Its deployment settings are missing. Whoever deploys it runs
          brand/brand.mjs on the build, which names the backend canister and the
          sign-in origin.
        </p>
      </div>
    </main>
  )
}

// How often a page that could not read its settings asks for them again
const AGAIN_MS = 5_000

// Such as a tab that a phone brings back before its network is there: the
// page loads again once the server answers
function NotLoaded() {
  useEffect(() => {
    let asking = false
    const again = () => {
      if (asking || document.visibilityState !== 'visible') return
      asking = true
      Promise.all([fetchPage(), fetchSettings('no-store')])
        .then(() => window.location.reload())
        .catch(() => {})
        .finally(() => {
          asking = false
        })
    }
    const timer = window.setInterval(again, AGAIN_MS)
    window.addEventListener('online', again)
    document.addEventListener('visibilitychange', again)
    return () => {
      window.clearInterval(timer)
      window.removeEventListener('online', again)
      document.removeEventListener('visibilitychange', again)
    }
  }, [])
  return (
    <main className="centered">
      <div className="card">
        <h1>The webmail could not load</h1>
        <p>Check your connection. This page tries again by itself.</p>
        <IconButton label="Reload" icon="refresh" onClick={reload} />
      </div>
    </main>
  )
}

// The page is the same file for every deployment, so its title and icons are
// set here
function applyHead(brand: Brand): void {
  document.title = brand.name
  const add = (rel: string, href: string, type?: string, sizes?: string) => {
    const link = document.createElement('link')
    link.rel = rel
    if (type) link.type = type
    if (sizes) link.setAttribute('sizes', sizes)
    link.href = href
    document.head.append(link)
  }
  for (const icon of brand.icons)
    add('icon', icon.href, icon.type, icon.sizes ?? undefined)
  if (brand.appleTouch) add('apple-touch-icon', brand.appleTouch)
}

// Once the settings are read, or could not be
function start(): void {
  if (settings) {
    applyHead(settings.brand)
    startTheme()
  }
  createRoot(document.getElementById('root')!).render(
    <StrictMode>
      {settings ? (
        <App />
      ) : settingsText === undefined ? (
        <NotLoaded />
      ) : (
        <NotConfigured />
      )}
      <UpdateBanner />
    </StrictMode>
  )
}

loadSettings().then(start, start)
