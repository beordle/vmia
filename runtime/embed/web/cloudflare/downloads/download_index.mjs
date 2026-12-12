const MANIFEST = /^(v[0-9][A-Za-z0-9._-]*)\/SHA256SUMS\.txt$/;
const CHECKSUM = /^([0-9a-f]{64}) [ *](vmia-[a-z0-9_-]+\.(?:tar\.gz|zip))$/;

const PLATFORM = {
    'vmia-macos-arm64.tar.gz': 'macOS · Apple Silicon',
    'vmia-macos-rosetta-x86_64.tar.gz': 'macOS · Rosetta (x86-64 guest)',
    'vmia-linux-x86_64.tar.gz': 'Linux · x86-64',
    'vmia-linux-aarch64.tar.gz': 'Linux · AArch64',
    'vmia-windows-x86_64.zip': 'Windows · x64',
    'vmia-windows-aarch64.zip': 'Windows · ARM64',
    'vmia-wasm.tar.gz': 'WebAssembly',
    'vmia-runtime.tar.gz': 'JavaScript SDK (npm)',
};

async function latestManifest(bucket) {
    let latest;
    let cursor;
    do {
        const page = await bucket.list({ prefix: 'v', cursor });
        for (const object of page.objects) {
            if (MANIFEST.test(object.key) && (!latest || object.uploaded > latest.uploaded)) {
                latest = object;
            }
        }
        cursor = page.truncated ? page.cursor : undefined;
    } while (cursor);
    return latest ? bucket.get(latest.key) : null;
}

function render(version, packages) {
    const base = `/downloads/${version}/`;
    const rows = packages.map(([, checksum, file]) => `
      <tr>
        <th scope="row">${PLATFORM[file] ?? file}</th>
        <td><a href="${base}${file}">${file}</a></td>
        <td><code>${checksum}</code></td>
      </tr>`).join('');
    const listing = rows ? `
    <p><strong>${version}</strong> · <a href="${base}SHA256SUMS.txt">Download SHA256SUMS.txt</a></p>
    <table>
      <thead><tr><th scope="col">Platform</th><th scope="col">Package</th><th scope="col">SHA-256</th></tr></thead>
      <tbody>${rows}</tbody>
    </table>` : '<p>No verified release is available yet.</p>';

    return `<!doctype html>
<html lang="en">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>VMIA downloads</title>
<style>
  :root { color-scheme: light; font-family: system-ui, sans-serif; color: #122340; background: #f3f7fc; }
  body { max-width: 70rem; margin: 0 auto; padding: clamp(1rem,4vw,3rem); }
  a { color: #164e9f; text-underline-offset: .18em; overflow-wrap: anywhere; }
  h1 { margin: 1.5rem 0 .5rem; }
  table { width: 100%; border-collapse: collapse; background: #fff; }
  th, td { padding: .75rem; border-bottom: 1px solid #cbd8e9; text-align: left; vertical-align: top; }
  thead { background: #e2edfb; }
  code { font-size: .82rem; overflow-wrap: anywhere; }
  @media (max-width: 40rem) { th, td { padding: .45rem; font-size: .9rem; } code { font-size: .75rem; } }
</style>
<body>
  <nav><a href="/">Back to wisp.me</a></nav>
  <main>
    <h1>VMIA downloads</h1>${listing}
  </main>
</body>
</html>`;
}

export async function downloadIndex(bucket, method) {
    // The release job writes the manifest after every archive passes public read-back.
    const manifest = await latestManifest(bucket);
    const version = manifest?.key.match(MANIFEST)[1];
    const text = manifest ? await manifest.text() : '';
    const packages = text.split(/\r?\n/).map(line => CHECKSUM.exec(line)).filter(Boolean);
    return new Response(method === 'HEAD' ? null : render(version, packages), {
        status: packages.length ? 200 : 404,
        headers: {
            'cache-control': 'no-cache',
            'content-type': 'text/html; charset=utf-8',
            'x-content-type-options': 'nosniff',
        },
    });
}
