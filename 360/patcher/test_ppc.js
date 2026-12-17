'use strict';
const { Asm } = require('./ppc.js');
let bad = 0;
function t(name, fn, want) {
  const a = new Asm(); fn(a); a.resolve();
  const got = a.words[a.words.length - 1];
  if (got !== want) { bad++; console.log('FAIL', name, got.toString(16), 'want', want.toString(16)); }
}
t('blr', (a) => a.blr(), 0x4E800020);
t('nop', (a) => a.nop(), 0x60000000);
t('mflr r0', (a) => a.mflr(0), 0x7C0802A6);
t('mtlr r0', (a) => a.mtlr(0), 0x7C0803A6);
t('mtctr r5', (a) => a.mtctr(5), 0x7CA903A6);
t('stwu r1,-16(r1)', (a) => a.stwu(1, -16, 1), 0x9421FFF0);
t('lwz r0,20(r1)', (a) => a.lwz(0, 20, 1), 0x80010014);
t('addi r3,r3,1', (a) => a.addi(3, 3, 1), 0x38630001);
t('lwbrx r3,r4,r5', (a) => a.lwbrx(3, 4, 5), 0x7C642C2C);
t('stwbrx r3,r4,r5', (a) => a.stwbrx(3, 4, 5), 0x7C642D2C);
t('xor r3,r4,r5', (a) => a.xor(3, 4, 5), 0x7C832A78);
t('clrlwi r3,r4,24', (a) => a.clrlwi(3, 4, 24), 0x5483063E);
t('add r3,r4,r5', (a) => a.add(3, 4, 5), 0x7C642A14);
t('subf r3,r4,r5', (a) => a.subf(3, 4, 5), 0x7C642850);
t('cntlzw r3,r4', (a) => a.cntlzw(3, 4), 0x7C830034);
t('cmpwi r3,0', (a) => a.cmpwi(3, 0), 0x2C030000);
t('cmpw r3,r4', (a) => a.cmpw(3, 4), 0x7C032000);
t('rlwimi r3,r4,8,16,23', (a) => a.rlwimi(3, 4, 8, 16, 23), 0x5083442E);
t('branch', (a) => { a.label('x'); a.nop(); a.b('x'); }, 0x4BFFFFFC);
t('bne back', (a) => { a.label('x'); a.nop(); a.bne('x'); }, 0x4082FFFC);
t('sldi r4,r4,32', (a) => a.sldi(4, 4, 32), 0x788407C6);
t('divdu r6,r4,r5', (a) => a.divdu(6, 4, 5), 0x7CC42B92);
t('mulhwu r3,r4,r5', (a) => a.mulhwu(3, 4, 5), 0x7C642816);
t('srawi r3,r4,31', (a) => a.srawi(3, 4, 31), 0x7C83FE70);
t('trap', (a) => a.trap(), 0x7FE00008);
console.log(bad ? bad + ' failed' : 'all ppc encodings ok');
process.exit(bad ? 1 : 0);
