// The page where a person allows an AI app. The canister checks everything
// again in `allow`, which the person's Internet Identity signs.
import { AuthClient } from '@icp-sdk/auth/client'
import { Actor, HttpAgent } from '@icp-sdk/core/agent'

import { idl, clientOf, registered } from './shared.js'

const byId = (id) => document.getElementById(id)
const { protocol, port, hostname, origin, search } = window.location
const local = hostname.endsWith('.localhost')

const settings = fetch('/settings.json').then((answer) => answer.json())
const asked = Object.fromEntries(new URLSearchParams(search))

function back(answer) {
  const to = new URL(asked.redirect_uri)
  for (const [name, value] of Object.entries(answer)) to.searchParams.set(name, value)
  if (asked.state !== undefined) to.searchParams.set('state', asked.state)
  to.searchParams.set('iss', origin)
  window.location.assign(to)
}

function start() {
  const client = clientOf(asked.client_id ?? '')
  // Never send the browser to an address that the app did not register
  if (!client || !registered(client, asked.redirect_uri ?? ''))
    throw new Error('This request is not valid. Start again in your AI app.')
  byId('app').textContent = client.client_name
  byId('host').textContent = new URL(asked.redirect_uri).host
  byId('cancel').onclick = () => back({ error: 'access_denied' })
  byId('cancel').disabled = false
  if (asked.response_type !== 'code' || asked.code_challenge_method !== 'S256')
    return back({ error: 'invalid_request' })
  const auth = new AuthClient({
    identityProvider: local
      ? {
          authorizeUrl: `${protocol}//id.ai.localhost:${port}/authorize`,
          canisterId: 'rdmx6-jaaaa-aaaaa-aaadq-cai',
        }
      : undefined,
    windowOpenerFeatures: 'toolbar=0,location=0,menubar=0,width=500,height=650',
    agentOptions: { host: origin, shouldFetchRootKey: local },
  })
  byId('allow').onclick = async () => {
    byId('allow').disabled = true
    byId('problem').textContent = ''
    try {
      const { canister: canisterId } = await settings
      const identity = await auth.signIn({ maxTimeToLive: 600n * 1_000_000_000n })
      const agent = await HttpAgent.create({ identity, host: origin, shouldFetchRootKey: local })
      const actor = Actor.createActor(idl, { agent, canisterId })
      const level = document.querySelector('[name=level]:checked').value
      const code = await actor.allow(
        asked.client_id,
        asked.redirect_uri,
        asked.code_challenge ?? '',
        asked.resource ?? `${origin}/mcp`,
        level
      )
      back({ code })
    } catch (error) {
      byId('problem').textContent = String(error?.message ?? error)
      byId('allow').disabled = false
    }
  }
  byId('allow').disabled = false
}

try {
  start()
} catch (error) {
  byId('problem').textContent = error.message
}
