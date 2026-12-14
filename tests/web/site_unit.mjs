// The page's Worker (runtime/embed/web/cloudflare/site.mjs) in Node, without Cloudflare: R2 and the
// rate limiting binding are stand-ins with their methods (refactor/39-terminals.md, section 6.3;
// refactor/40-wisp.md, section 7.2). Prints one line a check; exits 1 when one fails.
//
//   node tests/web/site_unit.mjs
import {handleTicket} from '../../runtime/embed/web/cloudflare/site.mjs';
import {clientKey, ticketProblem} from '../../runtime/embed/wisp/ticket.mjs';

let failures = 0;
function check(name, ok, detail = '') {
  console.log(`site: ${name} ${ok ? 'ok' : `FAILED ${detail}`}`);
  if (!ok) ++failures;
}
const SECRET = 'the secret both Workers hold, thirty-two bytes or more';

// ---- /ticket ------------------------------------------------------------------------------------
{
  const get = (method = 'GET') => new Request('https://play.example/ticket', {method});
  const answer = await handleTicket(get(), {secret: SECRET, ip: '2001:db8:1:2::5'});
  const body = await answer.json();
  check('ticket: minted for the /64', answer.status === 200 && answer.headers.get('cache-control') === 'no-store' &&
        !answer.headers.has('access-control-allow-origin') &&
        await ticketProblem(SECRET, body.ticket, clientKey('2001:db8:1:2::77')) === '' &&
        await ticketProblem(SECRET, body.ticket, clientKey('2001:db8:1:3::5')) !== '', JSON.stringify(body));
  check('ticket: no secret, 503; POST, 405', (await handleTicket(get(), {ip: '192.0.2.1'})).status === 503 &&
        (await handleTicket(get('POST'), {secret: SECRET, ip: '192.0.2.1'})).status === 405);
  const keys = [];
  const limiter = {limit: async ({key}) => (keys.push(key), {success: keys.length <= 1})};
  const first = await handleTicket(get(), {secret: SECRET, ip: '192.0.2.1', limiter});
  const second = await handleTicket(get(), {secret: SECRET, ip: '192.0.2.1', limiter});
  check('ticket: rate limited by client', first.status === 200 && second.status === 429 && keys[0] === '192.0.2.1');
}

process.exit(failures ? 1 : 0);
