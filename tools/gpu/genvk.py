#!/usr/bin/env python3
"""genvk.py VK.XML: make both ends of the guest's Vulkan driver.

Guest processes share the app's address space, so Vulkan structures cross
unchanged; only the calls themselves need translating. The guest side packs its
arguments in an array of uint64_t and makes a system call with the number of
the command, and the host side unpacks them with the host's calling convention
(Apple's differs for arguments on the stack). Neither includes Vulkan headers.

  runtime/gpu/vk_calls.inc         names, host functions, object bookkeeping
  rootfs/src/vulkan/vk_calls.inc   guest functions
"""
import os, sys
import xml.etree.ElementTree as ET

here = os.path.dirname(os.path.abspath(__file__))
root = ET.parse(sys.argv[1]).getroot()
def is_vk(e): return 'vulkan' in e.get('api', 'vulkan').split(',')

# ---- types: how each is passed ------------------------------------------------
ctype = {'void': 'void', 'char': 'uint32_t', 'float': 'float', 'double': 'double', 'int': 'int32_t', 'size_t': 'uint64_t',
         'uint8_t': 'uint8_t', 'uint16_t': 'uint16_t', 'uint32_t': 'uint32_t', 'int32_t': 'int32_t', 'uint64_t': 'uint64_t', 'int64_t': 'int64_t'}
handles, by_name = {}, {}
for t in root.find('types').findall('type'):
    if not is_vk(t): continue
    name = t.get('name') or t.findtext('name')
    by_name[name] = t
    cat, inner = t.get('category'), t.findtext('type')
    if cat == 'handle': ctype[name] = 'uint64_t'; handles[name] = (t.get('alias') or inner)
    elif cat == 'enum': ctype[name] = 'uint32_t'
    elif cat == 'bitmask': ctype[name] = 'uint64_t' if inner == 'VkFlags64' else 'uint32_t'
    elif cat == 'basetype' and inner in ctype: ctype[name] = ctype[inner]
    elif cat == 'funcpointer': ctype[name] = 'uint64_t'
for n, t in by_name.items():               # aliases of any of these
    a = t.get('alias')
    if a and a in ctype: ctype[n] = ctype[a]
ctype['VkResult'] = 'int32_t'

# ---- commands ----------------------------------------------------------------
platform, excluded, wanted = set(), set(), set()
window_system = {'VK_KHR_surface', 'VK_KHR_swapchain', 'VK_KHR_display', 'VK_KHR_display_swapchain', 'VK_EXT_debug_report', 'VK_EXT_debug_utils',
    'VK_KHR_get_surface_capabilities2', 'VK_KHR_get_display_properties2', 'VK_EXT_direct_mode_display', 'VK_EXT_display_surface_counter',
    'VK_EXT_display_control', 'VK_EXT_headless_surface', 'VK_KHR_shared_presentable_image', 'VK_EXT_hdr_metadata', 'VK_KHR_present_wait',
    'VK_KHR_present_wait2', 'VK_EXT_swapchain_maintenance1', 'VK_KHR_swapchain_maintenance1', 'VK_GOOGLE_display_timing', 'VK_EXT_present_timing',
    'VK_NV_low_latency2', 'VK_AMD_display_native_hdr', 'VK_EXT_acquire_drm_display', 'VK_NV_acquire_winrt_display', 'VK_KHR_android_surface'}
for f in root.findall('feature'):
    if is_vk(f): wanted.update(c.get('name') for c in f.iter('command'))
for x in root.find('extensions').findall('extension'):
    if 'vulkan' not in x.get('supported', '').split(','): continue
    names = {c.get('name') for r in x.findall('require') for c in r.findall('command')}
    (platform if x.get('platform') else excluded if x.get('name') in window_system else wanted).update(names)
# Written by hand in the guest.
special = {'vkGetInstanceProcAddr', 'vkGetDeviceProcAddr'}

class Command: pass
commands, aliases = {}, {}
for c in root.find('commands').findall('command'):
    if not is_vk(c): continue
    if c.get('alias'): aliases.setdefault(c.get('alias'), []).append(c.get('name')); continue
    k = Command(); k.name = c.find('proto').findtext('name'); k.ret = c.find('proto').findtext('type'); k.params = []
    for p in c.findall('param'):
        if not is_vk(p): continue
        text = ''.join(p.itertext())
        q = Command(); q.name = p.findtext('name'); q.type = p.findtext('type'); q.len = p.get('len')
        q.pointer = '*' in text or '[' in text; q.const = 'const' in text
        q.c = 'uint64_t' if q.pointer else ctype.get(q.type)
        k.params.append(q)
    commands[k.name] = k
def usable(k):
    names = [k.name] + aliases.get(k.name, [])
    return k.name not in special and any(n in wanted for n in names) and not any(n in platform or n in excluded for n in names)
calls = [k for k in commands.values() if usable(k)]
calls = [k for k in calls if all(p.c for p in k.params)]
calls.sort(key=lambda k: k.name)
index = {k.name: i for i, k in enumerate(calls)}
for k in calls: assert len(k.params) <= 16, k.name

# ---- objects a dead process leaves behind --------------------------------------
destroyer = {}
for k in calls:
    if not (k.name.startswith('vkDestroy') or k.name == 'vkFreeMemory'): continue
    if k.name in ('vkDestroyDevice', 'vkDestroyInstance'): destroyer[k.params[0].type] = k
    elif len(k.params) == 3 and k.params[1].type in handles: destroyer[k.params[1].type] = k
def created(k):
    p = k.params[-1]
    if not p.pointer or p.const or p.type not in destroyer or not k.name.startswith(('vkCreate', 'vkAllocateMemory')): return None
    count = '1'
    if p.len: count = '(uint32_t) a[%d]' % [q.name for q in k.params].index(p.len)
    return destroyer[p.type], count, len(k.params) - 1

def unpack(i, p):
    if p.c == 'float': return 'as_float(a[%d])' % i
    return '(%s) a[%d]' % (p.c, i) if p.c != 'uint64_t' else 'a[%d]' % i
note = '// Generated by tools/gpu/genvk.py from the Khronos registry; do not edit.\n'
ident = lambda k: k.name[2:]

h = [note, '#define VK_CALLS %d' % len(calls)]
h.append('static const char *const vk_names[VK_CALLS] = {\n%s\n};' % '\n'.join(
    '    "%s\\0",' % '\\0'.join([k.name] + sorted(aliases.get(k.name, []))) for k in calls))
h.append('static void *vk_functions[VK_CALLS];\n')
for i, k in enumerate(calls):
    ret = ctype[k.ret]
    call = '((%s (*)(%s)) vk_functions[%d])(%s)' % (ret, ', '.join(p.c for p in k.params), i, ', '.join(unpack(j, p) for j, p in enumerate(k.params)))
    body = '%s; return 0;' % call if ret == 'void' else 'return (uint64_t) %s;' % call
    made = created(k)
    if made:
        d, count, out = made
        # Pipelines can be created although the call as a whole failed.
        arrays = count != '1'
        body = 'int32_t r = %s; %sobjects_add((void *) a[%d], %s, a[0], %d); return (uint64_t) r;' % (call, '' if arrays else 'if (r >= 0) ', out, count, index[d.name])
    elif k in destroyer.values():
        body = 'objects_remove(a[%d]); %s' % (0 if len(k.params) == 2 else 1, body)
    h.append('static uint64_t host_%s(const uint64_t *a) { %s }' % (ident(k), body))
h.append('static uint64_t (*const vk_calls[VK_CALLS])(const uint64_t *) = {\n%s\n};' % '\n'.join('    host_%s,' % ident(k) for k in calls))
for n in ('DeviceWaitIdle', 'DestroyDevice', 'DestroyInstance', 'WaitForFences', 'WaitSemaphores', 'AllocateMemory', 'FreeMemory', 'MapMemory', 'MapMemory2',
          'UnmapMemory', 'UnmapMemory2', 'ResetFences'):
    h.append('#define VK_%s %d' % (n, index['vk' + n]))
open(os.path.join(here, '../../runtime/gpu/vk_calls.inc'), 'w').write('\n'.join(h) + '\n')

g = [note]
for i, k in enumerate(calls):
    ret = ctype[k.ret]
    ps = ', '.join('%s %s' % (p.c, p.name) for p in k.params)
    args = ', '.join('as_bits(%s)' % p.name if p.c == 'float' else p.name for p in k.params)
    g.append('static %s vk_%s(%s) { uint64_t a[] = {%s}; %slx_vulkan(%d, a); }' % (ret, ident(k), ps, args, '' if ret == 'void' else 'return (%s) ' % ret, i))
names = []
for i, k in enumerate(calls):
    for n in [k.name] + aliases.get(k.name, []): names.append((n, ident(k), i, int(k.params[0].type == 'VkPhysicalDevice')))
names.sort()
g.append('static const struct { const char *name; void *function; int index; bool physical; } vk_table[] = {   // sorted by name\n%s\n};' %
         '\n'.join('    {"%s", vk_%s, %d, %d},' % n for n in names))
g.append('#define VK_CALLS %d' % len(calls))
open(os.path.join(here, '../../rootfs/src/vulkan/vk_calls.inc'), 'w').write('\n'.join(g) + '\n')
print('%d commands, %d kinds of objects' % (len(calls), len(destroyer)))
