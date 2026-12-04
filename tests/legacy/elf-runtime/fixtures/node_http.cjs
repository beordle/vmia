const assert = require('node:assert/strict');
const http = require('node:http');

const server = http.createServer((request, response) => {
  assert.equal(request.method, 'GET');
  assert.equal(request.url, '/answer');
  response.setHeader('Content-Type', 'text/plain');
  response.end('42');
});

const deadline = setTimeout(() => { throw new Error('HTTP loopback timed out'); }, 60_000);
server.listen(0, '127.0.0.1', () => {
  const request = http.get({ host: '127.0.0.1', port: server.address().port, path: '/answer', agent: false },
    (response) => {
      assert.equal(response.statusCode, 200);
      assert.equal(response.headers['content-type'], 'text/plain');
      response.setEncoding('utf8');
      let body = '';
      response.on('data', (chunk) => { body += chunk; });
      response.on('end', () => {
        assert.equal(body, '42');
        server.close(() => {
          clearTimeout(deadline);
          console.log('Linux Node HTTP loopback returned 42');
        });
      });
    });
  request.on('error', (error) => { throw error; });
});
