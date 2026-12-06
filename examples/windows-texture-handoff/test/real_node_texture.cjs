const assert = require('node:assert/strict');
const bridge = require('./real_node_texture.node');

(async () => {
  let checks = 0;
  for (const [format, pixelFormat, transfer] of [
    [28, 'rgba', 'srgb'], [87, 'bgra', 'srgb'], [10, 'rgbaf16', 'scrgb-linear-80-nits'],
  ]) {
    let request = bridge.createExport(format);
    assert.deepEqual(request.textureInfo.codedSize, { width: 16, height: 16 }); checks++;
    assert.equal(request.textureInfo.pixelFormat, pixelFormat); checks++;
    assert.deepEqual(request.textureInfo.colorSpace, { primaries: 'bt709', transfer, matrix: 'rgb', range: 'full' }); checks++;
    const bytes = Buffer.from(request.textureInfo.handle.ntHandle);
    assert.equal(bytes.length, 8); checks++;
    assert.equal(bridge.handleIsOpen(bytes), true); checks++;
    await Promise.resolve();
    assert.equal(bridge.handleIsOpen(bytes), true); checks++;
    const released = request.allReferencesReleased;
    request = null;
    global.gc();
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(bridge.handleIsOpen(bytes), true); checks++;
    released();
    assert.equal(bridge.handleIsOpen(bytes), false); checks++;
    released();
    assert.equal(bridge.handleIsOpen(bytes), false); checks++;
    console.log(`format=${format} real_native_callback=1 promise_did_not_release=1 callback_retained=1 idempotent_release=1`);
  }
  assert.throws(() => bridge.createExport(999), /Unsupported/); checks++;
  // Unimported requests also have an actual V8 finalizer, not a mock release.
  let unimported = bridge.createExport(28);
  const abandonedBytes = Buffer.from(unimported.textureInfo.handle.ntHandle);
  unimported = null;
  for (let attempt = 0; attempt < 20 && bridge.handleIsOpen(abandonedBytes); attempt++) {
    global.gc();
    await new Promise(resolve => setImmediate(resolve));
  }
  assert.equal(bridge.handleIsOpen(abandonedBytes), false); checks++;
  console.log(`checks=${checks} actual_node_api=1 actual_gpu_resources=1 unimported_finalizer=1 electron_launches=0 sandbox_launches=0 neural_evaluations=0`);
})().catch(error => { console.error(error); process.exitCode = 1; });
