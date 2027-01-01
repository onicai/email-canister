// The official MCP client against the agents' endpoint, for
// test/canister/test_agent_endpoint.py:
//
//   node client.mjs <origin> <mode> <access token> <refresh token> <calls>
//
// mode: "default" begins with initialize, "auto" asks for the newest version.
// calls: a JSON list of {name, arguments}. Prints, as JSON, the version, the
// tools' names, each call's result and the tokens at the end.

import { Client, StreamableHTTPClientTransport } from '@modelcontextprotocol/client'

const [origin, mode, access, refresh, calls] = process.argv.slice(2)
let tokens = { access_token: access, refresh_token: refresh, token_type: 'Bearer' }

const authProvider = {
  redirectUrl: 'https://app.example/back',
  clientMetadata: { redirect_uris: ['https://app.example/back'], token_endpoint_auth_method: 'none' },
  clientInformation: () => ({ client_id: 'app' }),
  tokens: () => tokens,
  saveTokens: (given) => void (tokens = given),
  redirectToAuthorization: () => {
    throw new Error('the person would have to connect the agent again')
  },
  saveCodeVerifier: () => {},
  codeVerifier: () => '',
}

const client = new Client(
  { name: 'test', version: '1' },
  mode === 'auto' ? { versionNegotiation: { mode: 'auto' } } : {}
)
await client.connect(new StreamableHTTPClientTransport(new URL(`${origin}/mcp`), { authProvider }))
const { tools } = await client.listTools()
const results = []
for (const call of JSON.parse(calls)) results.push(await client.callTool(call))
console.log(
  JSON.stringify({
    version: client.getNegotiatedProtocolVersion?.() ?? null,
    instructions: client.getInstructions?.() ?? null,
    tools: tools.map((tool) => tool.name),
    results,
    tokens,
  })
)
await client.close()
