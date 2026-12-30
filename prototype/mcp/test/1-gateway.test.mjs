// The cheapest things that could show that it can't work
import assert from 'node:assert/strict'
import { test } from 'node:test'

import { origin, post, stats } from './support.mjs'

test('a stranger gets a 401 with the way to sign in, at no update call', async () => {
  const before = stats()
  for (const headers of [{}, { Authorization: 'Bearer mcpa_guess' }, { Authorization: `Bearer mcpa_${'0'.repeat(64)}` }]) {
    const answer = await post('/mcp', { jsonrpc: '2.0', id: 1, method: 'tools/list' }, headers)
    assert.equal(answer.status, 401)
    assert.match(answer.headers.get('www-authenticate') ?? '', /resource_metadata="[^"]+\/mcp"/)
  }
  // A front canister does not know the tokens, so a guess of the right shape
  // costs an update call there
  assert.equal(stats().updates - before.updates, process.env.MCP_FRONT ? 1 : 0)
})

test('the metadata names this server', async () => {
  const resource = await (await fetch(`${origin}/.well-known/oauth-protected-resource/mcp`)).json()
  assert.equal(resource.resource, `${origin}/mcp`)
  assert.deepEqual(resource.authorization_servers, [origin])
  const server = await (await fetch(`${origin}/.well-known/oauth-authorization-server`)).json()
  assert.equal(server.issuer, origin)
  assert.deepEqual(server.code_challenge_methods_supported, ['S256'])
})

test('a POST whose answer differs each time comes back through an update call', async () => {
  const before = stats()
  const answer = await post('/oauth/register', { client_name: 'X', redirect_uris: ['https://app.example/cb'] })
  assert.equal(answer.status, 201)
  assert.match((await answer.json()).client_id, /^c1\./)
  assert.equal(stats().updates, before.updates + 1)
})

test('what the gateway does with a preflight', async (t) => {
  const answer = await fetch(`${origin}/mcp`, {
    method: 'OPTIONS',
    headers: {
      Origin: 'https://app.example',
      'Access-Control-Request-Method': 'POST',
      'Access-Control-Request-Headers': 'authorization',
    },
  })
  t.diagnostic(`${answer.status}, allows: ${answer.headers.get('access-control-allow-headers')}`)
})
