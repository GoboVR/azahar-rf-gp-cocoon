// Feed every Android diagnostic code to the actual Worker validator, offline.
import assert from 'node:assert/strict'
import {readFileSync} from 'node:fs'
import {valid} from '../../gp-reports/worker.mjs'

const source = readFileSync(new URL(
    '../../../src/android/app/src/main/java/org/citra/citra_emu/utils/CrashReport.kt',
    import.meta.url), 'utf8')
const sample = {id: '00000000-0000-0000-0000-000000000001', build: 'test', variant: 'solo',
    model: 'Synthetic', androidApi: 34, ramMiB: 4096, game: '0000000000000000'}
const wire = stage => stage.toLowerCase().replace(/[ -]/g, '_')
const stages = [...source.match(/val gpuStages = setOf\(([^)]+)\)/)[1].matchAll(/"([^"]+)"/g)]
    .map(match => match[1])
const reasons = new Map([...source.matchAll(/"(100[1-7])" to "(\w+)"/g)]
    .map(([, code, kind]) => [code, kind]))
const details = [...source.matchAll(/"(100[1-7]) ([^"]+)" to "(\w+)"/g)]
const phases = source.match(/phase=\(([^)]+)\)/)[1].split('|')
const causes = source.match(/Display fallback screen=.*cause=\(([^)]+)\)/)[1].split('|')
const core = readFileSync(new URL('../../../src/core/core.cpp', import.meta.url), 'utf8')
for (const [,phase] of core.matchAll(/"(init_[a-z]+)"/g)) assert.ok(phases.includes(phase), phase)
for (const cause of causes) {
    for (const reason of [...reasons.values(), 'native', 'unknown', 'restore'])
        assert.ok(valid({...sample, reason, displayFallback: '2 ' + cause}), cause)
}
assert.ok(stages.length && details.length && phases.length)
assert.equal(new Set(stages.map(wire)).size, stages.length)
for (const stage of stages) {
    assert.ok(valid({...sample, reason: 'driver', gpuFault: wire(stage) + ' vk=-13'}), stage)
}
for (const [, code, message, detail] of details) {
    const stage = stages.filter(s => message.startsWith(s + ' ')).sort((a, b) => b.length - a.length)[0]
    assert.ok(stage, message)
    assert.ok(valid({...sample, reason: reasons.get(code), gpuFault: wire(stage) + ' ' + detail}), message)
}
for (const phase of phases) {
    assert.ok(valid({...sample, reason: 'restore', restoreFault: phase + ' stream same'}), phase)
}
console.log('PASS Android -> Worker', stages.length, 'stages,', details.length, 'details,',
    phases.length, 'restore phases')
