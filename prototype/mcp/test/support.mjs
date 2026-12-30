import { execFileSync } from 'node:child_process'
import { createHash, randomBytes } from 'node:crypto'

import { Client, StreamableHTTPClientTransport } from '@modelcontextprotocol/client'
import { Actor, HttpAgent } from '@icp-sdk/core/agent'
import { Ed25519KeyIdentity } from '@icp-sdk/core/identity'

import { idl } from '../page/shared.js'

export const origin = process.env.MCP_ORIGIN
export const canisterId = process.env.MCP_CANISTER // has the mails and the rights
export const CALLBACK = 'http://127.0.0.1:45454/callback'

export function icp(...args) {
  return execFileSync('icp', [...args, '--environment', 'local', '--identity', 'email-canister-test'], {
    encoding: 'utf8',
  })
}
export const admin = (method, argument) => icp('canister', 'call', 'mcp', method, argument)

export function stats(canister = 'mcp') {
  const out = icp('canister', 'call', canister, 'stats', '()')
  const number = (name) => Number(out.match(new RegExp(`${name} = ([\\d_]+)`))[1].replaceAll('_', ''))
  return { updates: number('updates'), instructions: number('instructions'), balance: number('balance') }
}

export async function person() {
  const identity = Ed25519KeyIdentity.generate()
  const agent = await HttpAgent.create({ identity, host: origin, shouldFetchRootKey: true })
  return Actor.createActor(idl, { agent, canisterId })
}

// What the Allow page does once the person has signed in
export async function approve(who, url, level) {
  const p = url.searchParams
  const code = await who.allow(
    p.get('client_id'),
    p.get('redirect_uri'),
    p.get('code_challenge'),
    p.get('resource'),
    level
  )
  return new URLSearchParams({ code, state: p.get('state') ?? '', iss: origin })
}

export function provider() {
  const kept = {}
  return {
    kept,
    redirectUrl: CALLBACK,
    clientMetadata: {
      client_name: 'Test App',
      redirect_uris: [CALLBACK],
      grant_types: ['authorization_code', 'refresh_token'],
      response_types: ['code'],
      token_endpoint_auth_method: 'none',
    },
    state: () => 'state-1',
    clientInformation: () => kept.client,
    saveClientInformation: (client) => void (kept.client = client),
    tokens: () => kept.tokens,
    saveTokens: (tokens) => void (kept.tokens = tokens),
    redirectToAuthorization: (url) => void (kept.url = url),
    saveCodeVerifier: (verifier) => void (kept.verifier = verifier),
    codeVerifier: () => kept.verifier,
  }
}

export const newClient = (mode) =>
  new Client({ name: 'test', version: '1' }, mode ? { versionNegotiation: { mode } } : {})
export const newTransport = (authProvider) =>
  new StreamableHTTPClientTransport(new URL(`${origin}/mcp`), { authProvider })

// An official client that went through the whole sign-in
export async function connect(who, level, mode) {
  const auth = provider()
  const first = newTransport(auth)
  let refused
  await newClient(mode)
    .connect(first)
    .catch((error) => (refused = error))
  if (!auth.kept.url) throw new Error(`no sign-in was asked for: ${refused}`)
  await first.finishAuth(await approve(who, auth.kept.url, level))
  const client = newClient(mode)
  await client.connect(newTransport(auth))
  return { client, auth }
}

export const post = (path, body, headers = {}) =>
  fetch(origin + path, {
    method: 'POST',
    headers: { 'Content-Type': typeof body === 'string' ? 'application/x-www-form-urlencoded' : 'application/json', ...headers },
    body: typeof body === 'string' ? body : JSON.stringify(body),
  })

export const list = (token) =>
  post('/mcp', { jsonrpc: '2.0', id: 1, method: 'tools/list' }, {
    Authorization: `Bearer ${token}`,
    Accept: 'application/json, text/event-stream',
    'MCP-Protocol-Version': '2025-11-25',
  })

// The same by hand, to try what an official client never does
export async function byHand(who, level = 'mail.read') {
  const client = await (await post('/oauth/register', { client_name: 'By hand', redirect_uris: [CALLBACK] })).json()
  const verifier = randomBytes(32).toString('base64url')
  const challenge = createHash('sha256').update(verifier).digest('base64url')
  const code = await who.allow(client.client_id, CALLBACK, challenge, `${origin}/mcp`, level)
  const fields = {
    grant_type: 'authorization_code',
    code,
    client_id: client.client_id,
    redirect_uri: CALLBACK,
    code_verifier: verifier,
    resource: `${origin}/mcp`,
  }
  const redeem = (changes = {}) => post('/oauth/token', new URLSearchParams({ ...fields, ...changes }).toString())
  const refresh = (token) =>
    post(
      '/oauth/token',
      new URLSearchParams({ grant_type: 'refresh_token', refresh_token: token, client_id: client.client_id }).toString()
    )
  return { redeem, refresh }
}
