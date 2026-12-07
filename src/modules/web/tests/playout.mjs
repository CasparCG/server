import assert from 'node:assert/strict';
import {execFile, spawn} from 'node:child_process';
import {once} from 'node:events';
import {closeSync, openSync} from 'node:fs';
import {mkdir, readFile, readdir, rename, statfs, unlink, writeFile} from 'node:fs/promises';
import net from 'node:net';
import {join, resolve} from 'node:path';
import {setTimeout as delay} from 'node:timers/promises';
import {promisify} from 'node:util';

const run = promisify(execFile);

async function eventually(check, timeout = 10000) {
    const deadline = Date.now() + timeout;
    for (;;) {
        try {
            return await check();
        } catch (error) {
            if (Date.now() >= deadline) throw error;
            await delay(80);
        }
    }
}

function command(port, message, status = 202) {
    return new Promise((ok, fail) => {
        const socket = net.createConnection(port, '127.0.0.1');
        let response = '';
        socket.setEncoding('utf8');
        socket.setTimeout(12000, () => socket.destroy(new Error(`AMCP timeout: ${message}`)));
        socket.on('error', fail);
        socket.on('close', () => fail(new Error(`AMCP connection closed: ${message}`)));
        socket.on('connect', () => socket.write(message + '\r\n'));
        socket.on('data', chunk => {
            response += chunk;
            const lines = response.split('\r\n');
            if (lines.length < (response.startsWith('201 ') ? 3 : 2)) return;
            socket.destroy();
            try {
                if (message === 'PING') assert.equal(lines[0], 'PONG');
                else assert.equal(Number(lines[0].slice(0, 3)), status, message + ' -> ' + response);
                ok(lines[1]);
            } catch (error) { fail(error); }
        });
    });
}

function colorCounts(pixels) {
    const counts = {picture: 0, magenta: 0, green: 0};
    for (let i = 0; i < pixels.length; i += 3) {
        const r = pixels[i], g = pixels[i + 1], b = pixels[i + 2];
        if (r + g + b > 110) counts.picture++;
        if (r > 110 && g < 95 && b > 110) counts.magenta++;
        if (r < 110 && g > 130 && b < 140) counts.green++;
    }
    return counts;
}

export async function withPlayout({exe, workDir, ffmpeg, videoMode, setup, cachePath, expectCefReady = true}, test) {
    const work = resolve(workDir);
    await mkdir(work, {recursive: true});
    assert.deepEqual(await readdir(work), [], 'Use a fresh output directory for each run');
    const media = join(work, 'media');
    const template = join(work, 'template');
    for (const dir of [media, template, join(work, 'data'), join(work, 'log')]) await mkdir(dir);
    await setup({template, media});
    const windows = process.platform === 'win32';
    if (!windows) {
        assert.ok(process.env.DISPLAY, 'Run under Xvfb or an X display');
        const shm = await statfs('/dev/shm');
        console.log('Display:', process.env.DISPLAY, 'Available /dev/shm MiB:', Math.floor(shm.bavail * shm.bsize / 1048576));
    }
    // Each listener has its own channel command queue. PRINT must be able to run
    // while a graphic is still handling CG PLAY on the control listener.
    const listeners = [net.createServer(), net.createServer()];
    let ports;
    try {
        await Promise.all(listeners.map(listener => {
            const ready = once(listener, 'listening');
            listener.listen(0, '127.0.0.1');
            return ready;
        }));
        ports = listeners.map(listener => listener.address().port);
    } finally {
        await Promise.all(listeners.filter(listener => listener.listening).map(listener =>
            new Promise(ok => listener.close(ok))));
    }
    const xmlPath = name => resolve(work, name).replaceAll('\\', '/').replaceAll('&', '&amp;').replaceAll('<', '&lt;') + '/';
    const config = join(work, 'casparcg.config');
    await writeFile(config, `<configuration>
<paths>${['media','log','data','template'].map(name => `<${name}-path>${xmlPath(name)}</${name}-path>`).join('')}</paths>
<channels><channel><video-mode>${videoMode}</video-mode></channel></channels>
<controllers>${ports.map(port => `<tcp><host>127.0.0.1</host><port>${port}</port><protocol>AMCP</protocol></tcp>`).join('')}</controllers>
<html><enable-gpu>${windows}</enable-gpu>${windows ? '<angle-backend>d3d11</angle-backend>' : ''}${cachePath ? `<cache-path>${xmlPath(cachePath)}</cache-path>` : ''}</html>
</configuration>`);
    const logPath = join(work, 'server.log');
    const log = openSync(logPath, 'w');
    let server;
    try {
        server = spawn(resolve(exe), [config], {cwd: work, stdio: ['pipe', log, log], windowsHide: true});
    } finally { closeSync(log); }
    const stopped = new Promise((ok, fail) => {
        server.once('error', fail);
        server.once('exit', (code, signal) => ok({code, signal}));
    });
    const amcp = (message, status) => command(ports[0], message, status);
    const seenInLog = pattern => eventually(async () => assert.match(await readFile(logPath, 'utf8'), pattern));
    let printNumber = 0;
    async function capture(name, condition) {
        return eventually(async () => {
            const attempt = 'frame-' + ++printNumber;
            const image = join(media, attempt + '.png');
            await command(ports[1], 'PRINT 1 ' + attempt);
            try {
                const {stdout} = await eventually(() => run(ffmpeg, ['-v', 'error', '-threads', '1', '-i', image,
                    '-vf', 'scale=320:180', '-frames:v', '1', '-threads', '1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                    {encoding: 'buffer', maxBuffer: 1024 * 1024, timeout: 5000, windowsHide: true}), 2000);
                assert.equal(stdout.length, 320 * 180 * 3);
                const counts = colorCounts(stdout);
                assert.ok(condition(counts), name + ': ' + JSON.stringify(counts));
                await rename(image, join(media, name + '.png'));
                console.log(name, counts);
                return counts;
            } finally {
                await unlink(image).catch(error => { if (error.code !== 'ENOENT') throw error; });
            }
        });
    }
    async function exercise() {
        await eventually(() => amcp('PING'), 30000);
        await seenInLog(expectCefReady ? /\[web\] Using CEF [0-9]+\./ : /\[web\] Failed to initialize CEF/);
        if (windows) await seenInLog(/D3D11: Selected adapter:/);
        await test({amcp, capture, seenInLog});
    }
    let testError;
    try {
        await Promise.race([exercise(), stopped.then(result => { throw new Error('CasparCG exited: ' + JSON.stringify(result)); })]);
    } catch (error) {
        testError = error;
        throw error;
    } finally {
        if (server.pid && server.exitCode === null && server.signalCode === null) {
            const killed = amcp('KILL').catch(() => {});
            server.stdin.end();
            const result = await Promise.race([stopped, delay(5000, undefined, {ref: false})]);
            if (!result) {
                server.kill('SIGKILL');
                await stopped;
                if (!testError) throw new Error('CasparCG failed to shut down');
            }
            await killed;
        }
        if (server.pid && !testError) {
            const {code, signal} = await stopped;
            assert.equal(signal, null, 'CasparCG stopped with a signal');
            assert.equal(code, 0, 'CasparCG returned a nonzero exit code');
        }
    }
}
