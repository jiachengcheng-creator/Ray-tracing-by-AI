import os

root = r'C:\Users\jiach\Documents\Default Project\rt_gui_cpp'
spvs = {
    'rt_render': 'shaders/rt_render.comp.spv',
    'rt_render_hw': 'shaders/rt_render_hw.comp.spv',
    'screen_vert': 'shaders/screen.vert.spv',
    'screen_frag': 'shaders/screen.frag.spv',
}
out = []
out.append('// Auto-generated: SPIR-V bytes embedded so the exe runs standalone.')
out.append('// Regenerate with: python tools/embed_shaders.py')
for name, rel in spvs.items():
    p = os.path.join(root, 'build', rel)
    data = open(p, 'rb').read()
    out.append('static const unsigned char %s_spv[%d] = {' % (name, len(data)))
    for i in range(0, len(data), 24):
        chunk = ', '.join(str(b) for b in data[i:i + 24])
        out.append('  ' + chunk + ',')
    out.append('};')
out.append('')
out.append('struct EmbeddedSpv { const char* name; const unsigned char* data; size_t size; };')
out.append('static const EmbeddedSpv kEmbeddedSpvs[] = {')
for name, rel in spvs.items():
    out.append('  { "%s", %s_spv, sizeof(%s_spv) },' % (rel, name, name))
out.append('  { nullptr, nullptr, 0 }')
out.append('};')
open(os.path.join(root, 'src', 'shaders_embedded.h'), 'w').write('\n'.join(out))
print('written', len('\n'.join(out)), 'bytes')