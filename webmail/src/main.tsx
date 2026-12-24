// First: it must not wait for the settings, which the modules below do
import './keptTheme'
import { StrictMode } from 'react'
import { createRoot } from 'react-dom/client'

import { App } from './App'
import { IconButton } from './Buttons'
import { settings, settingsText, type Brand } from './settings'
import { reload, UpdateBanner } from './Update'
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

function NotLoaded() {
  return (
    <main className="centered">
      <div className="card">
        <h1>The webmail could not load</h1>
        <p>Check your connection, then reload the page.</p>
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

if (settings) applyHead(settings.brand)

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
