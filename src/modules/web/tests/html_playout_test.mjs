import assert from 'node:assert/strict';
import {once} from 'node:events';
import {writeFile} from 'node:fs/promises';
import {createServer} from 'node:http';
import {join, resolve} from 'node:path';
import {withPlayout} from './playout.mjs';

const [exe, workDir, ffmpeg] = process.argv.slice(2);
assert.ok(exe && workDir && ffmpeg, 'Usage: node html_playout_test.mjs <casparcg> <empty output directory> <ffmpeg>');
// The slow response gives the iframe a real, in-flight navigation to cancel.
let observedCancellation;
const cancelled = new Promise(ok => { observedCancellation = ok; });
const pages = createServer((request, response) => {
    if (request.url === '/slow') response.once('close', observedCancellation);
    else response.writeHead(404).end();
});
const ready = once(pages, 'listening');
pages.listen(0, '127.0.0.1');
await ready;
try {
    await withPlayout({exe, workDir, ffmpeg, videoMode: '720p2500', async setup({template}) {
        await writeFile(join(template, 'classic.html'), `<!doctype html>
<div style="width:260px;height:90px;background:#a030a8"></div>
<script>
function play() {}
function update(data) {
    if (data !== '{}') return;
    const frame = document.createElement('iframe');
    frame.hidden = true;
    document.body.append(frame);
    frame.src = 'http://127.0.0.1:${pages.address().port}/slow';
    setTimeout(() => { frame.src = 'missing-subframe.html'; }, 400);
}
</script>`);
        await writeFile(join(template, 'main-failure.html'), `<!doctype html>
<div style="position:absolute;right:0;width:260px;height:90px;background:#32d54f"></div>
<script>function play() {} function update(data) { if (data === '{}') location.href = 'missing-main-frame.html'; }</script>`);
    }}, async ({amcp, capture, seenInLog}) => {
        await amcp('CG 1-10 ADD 1 classic 1');
        await capture('01-classic', pixels => pixels.magenta > 500);
        await amcp('CG 1-10 UPDATE 1 "{}"');
        await seenInLog(
            /\[warning\][ \t]+html ERR_FILE_NOT_FOUND while loading url: "[^"\r\n]*\/missing-subframe\.html"\r?$/m);
        await Promise.race([cancelled, new Promise((_, fail) =>
            setTimeout(() => fail(new Error('Child navigation was never cancelled')), 5000).unref())]);
        await capture('02-classic-after-subframe-error', pixels => pixels.magenta > 500);
        await amcp('CG 1-20 ADD 1 main-failure 1');
        await capture('03-main-frame-loaded', pixels => pixels.magenta > 500 && pixels.green > 500);
        await amcp('CG 1-20 UPDATE 1 "{}"');
        await seenInLog(/missing-main-frame\.html/);
        await capture('04-main-frame-failed', pixels => pixels.magenta > 500 && pixels.green < 10);

        // CEF permits only one browser process to own a given cache directory.
        // Keep this server running while a second CasparCG instance tries the same profile.
        await withPlayout({exe, ffmpeg, videoMode: '720p2500', workDir: join(workDir, 'cef-init-failure'),
            cachePath: resolve(workDir, 'cef-cache'), expectCefReady: false, async setup({template}) {
                await writeFile(join(template, 'existing.html'), '<!doctype html><title>Existing template</title>');
            }}, async ({amcp: second, capture: captureSecond}) => {
            await second('CG 1-10 ADD 1 existing 1', 404);
            await second('PLAY 1-10 [HTML] existing', 404);
            await second('PLAY 1-10 GREEN');
            await captureSecond('01-color-after-cef-failure', pixels => pixels.green > 50000);
        });
        await capture('05-original-after-cache-collision', pixels => pixels.magenta > 500 && pixels.green < 10);
    });
} finally {
    pages.closeAllConnections();
    await new Promise(ok => pages.close(ok));
}
