// The theme this browser kept, shown before the deployment's settings are
// read, so that the page does not first show the other one. main.tsx imports
// this first. theme.ts, which waits for the settings, takes over from here,
// and drops the choice when the brand has no dark theme.

import { stored } from './storage'

export const THEME_KEY = 'theme'

const kept = stored(THEME_KEY)
export const keptTheme = kept === 'light' || kept === 'dark' ? kept : 'system'

if (keptTheme !== 'system') document.documentElement.dataset.theme = keptTheme
