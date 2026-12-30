import assert from 'node:assert/strict'
import { test } from 'node:test'

import { admin, byHand, connect, list, person, stats } from './support.mjs'

const said = (result) => result.content[0].text

for (const mode of [undefined, 'auto']) {
  const name = mode ?? 'default'
  test(`the official client signs in, reads and is refused a draft (${name})`, async (t) => {
    const who = await person()
    const { client } = await connect(who, 'mail.read', mode)
    t.diagnostic(`protocol: ${client.getNegotiatedProtocolVersion?.() ?? 'not told'}`)
    const names = (await client.listTools()).tools.map((tool) => tool.name)
    assert.deepEqual(names, ['list_mails', 'read_mail'])
    const mails = JSON.parse(said(await client.callTool({ name: 'list_mails', arguments: {} })))
    assert.equal(mails.length, 5)
    assert.match(said(await client.callTool({ name: 'read_mail', arguments: { id: '2' } })), /12 chairs/)
    const draft = { name: 'write_draft', arguments: { to: 'a@example.com', subject: 's', body: 'b' } }
    const refused = await client.callTool(draft)
    assert.equal(refused.isError, true)
    assert.match(said(refused), /may only read/)
    assert.deepEqual(await who.drafts(), [])
    const [agent] = await who.agents()
    assert.equal(agent.name, 'Test App')
    // Removed: refused at the next question
    await who.remove_agent(agent.id)
    await assert.rejects(client.callTool({ name: 'list_mails', arguments: {} }))
  })
}

test('an agent that may write drafts does, for its own person only', async () => {
  const [who, other] = [await person(), await person()]
  const { client } = await connect(who, 'mail.draft', 'auto')
  assert.equal((await client.listTools()).tools.length, 3)
  await client.callTool({ name: 'write_draft', arguments: { to: 'a@example.com', subject: 's', body: 'b' } })
  const [draft] = await who.drafts()
  assert.equal(draft.written_by, 'Test App')
  assert.deepEqual(await other.drafts(), [])
  const [agent] = await who.agents()
  await assert.rejects(other.remove_agent(agent.id))
})

test('codes: only with the right proof, only once', async () => {
  const who = await person()
  const wrong = await byHand(who)
  assert.equal((await wrong.redeem({ code_verifier: 'x'.repeat(43) })).status, 400)
  assert.equal((await wrong.redeem({ client_id: 'c1.other' })).status, 400)
  assert.equal((await wrong.redeem({ resource: 'https://other.example/mcp' })).status, 400)
  assert.equal((await wrong.redeem({ code: 'mcpc_guess' })).status, 400)
  const tokens = await (await wrong.redeem()).json()
  assert.equal((await list(tokens.access_token)).status, 200)
  assert.equal((await wrong.redeem()).status, 400)
  assert.equal((await list(tokens.access_token)).status, 401) // a replayed code ends the access
})

test('refresh tokens: rotated, and a reused one ends the access', async () => {
  const who = await person()
  const { redeem, refresh } = await byHand(who)
  const first = await (await redeem()).json()
  const second = await (await refresh(first.refresh_token)).json()
  assert.equal((await list(first.access_token)).status, 401)
  assert.equal((await list(second.access_token)).status, 200)
  assert.equal((await refresh(first.refresh_token)).status, 400)
  assert.equal((await list(second.access_token)).status, 401)
  // The word that tells an app to ask the person again
  const dead = await refresh(second.refresh_token)
  assert.deepEqual([dead.status, (await dead.json()).error], [400, 'invalid_grant'])
})

test('all access can be ended at once', async () => {
  const tokens = await (await (await byHand(await person())).redeem()).json()
  assert.equal((await list(tokens.access_token)).status, 200)
  admin('end_all', '()')
  assert.equal((await list(tokens.access_token)).status, 401)
  assert.match(admin('seen', '()'), /POST \/mcp/)
})

test('an expired code and an expired token are refused', async (t) => {
  t.after(() => admin('set_lifetimes', '(120 : nat64, 3600 : nat64, 7776000 : nat64)'))
  const who = await person()
  admin('set_lifetimes', '(1 : nat64, 8 : nat64, 60 : nat64)')
  const late = await byHand(who)
  await new Promise((done) => setTimeout(done, 3000))
  assert.equal((await late.redeem()).status, 400)
  admin('set_lifetimes', '(120 : nat64, 8 : nat64, 60 : nat64)')
  const { redeem } = await byHand(who)
  const tokens = await (await redeem()).json()
  assert.equal((await list(tokens.access_token)).status, 200)
  await new Promise((done) => setTimeout(done, 9000))
  assert.equal((await list(tokens.access_token)).status, 401)
})

test('what the calls cost and how long they take here', async (t) => {
  const { client } = await connect(await person(), 'mail.draft', 'auto')
  const calls = [
    ['list_mails', {}],
    ['read_mail', { id: '1' }],
    ['read_mail', { id: '4' }],
    ['read_mail', { id: '5' }],
    ['write_draft', { to: 'a@example.com', subject: 's', body: 'b' }],
  ]
  for (const [name, args] of calls) {
    const rounds = 5
    const [before, front] = [stats(), stats('front')]
    const start = performance.now()
    let size = 0
    for (let i = 0; i < rounds; ++i) size = said(await client.callTool({ name, arguments: args })).length
    const ms = (performance.now() - start) / rounds
    const after = stats()
    t.diagnostic(
      `${name} ${JSON.stringify(args).slice(0, 12)}: ${size} chars, ${Math.round(ms)} ms, ` +
        `${after.instructions} instructions, ${Math.round((before.balance - after.balance) / rounds)} cycles` +
        (process.env.MCP_FRONT ? `, front ${Math.round((front.balance - stats('front').balance) / rounds)} cycles` : '')
    )
  }
})
