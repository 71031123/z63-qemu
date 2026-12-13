/*
 * z63m4count -- count how often each listed PC executes, split at a trigger.
 *
 * Written for the Cortex-M4 side of the Z6III model: it deliberately uses no
 * register descriptors, because the M-profile register names (r0..r12, sp, lr,
 * pc, xpsr) do not match the AArch64 names (x0..x30) that libz63ftrace.so
 * looks up -- that is why the older plugin reports "5 functions" and then no
 * hits at all when it is pointed at M4 addresses.
 *
 *   -plugin libz63m4count.so,funcs=<file>,out=<file>[,trigger=0xPC][,trace=0xPC]
 *
 * funcs=  one address per line, "0x08034d18"
 * out=    where to write; stderr if omitted
 * trigger= optional; counts before its first execution are reported as
 *          `before`, everything after as `after`.  With no trigger every hit
 *          counts as `after`, so the tool still works as a plain counter.
 * trace=  optional; every execution of that PC is also written as one
 *          `hit pc=... n=... us=...` line (capped), which turns a total into a
 *          time distribution -- needed to tell "the event stopped" from "the
 *          event still fires but the work behind it fails".
 *
 * Read-only: it observes execution and writes a host file. No guest state is
 * read except the instruction address QEMU already hands the plugin.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

typedef struct {
    uint64_t pc;
    uint64_t before;
    uint64_t after;
    int64_t  first_after_us;
} Fn;

static GHashTable *fns;
static FILE *out;
static int64_t t0;
static uint64_t trigger_pc;
static int trigger_seen;
static int triggered = 1;          /* no trigger -> everything is "after" */
static int64_t trigger_us;
static uint64_t trace_pc;
static uint64_t trace_n;
#define TRACE_CAP 400

static void cb_trace(unsigned int idx, void *udata)
{
    if (trace_n >= TRACE_CAP) {
        return;
    }
    trace_n++;
    fprintf(out, "hit pc=0x%" PRIx64 " n=%" PRIu64 " us=%" PRId64 "\n",
            trace_pc, trace_n, g_get_monotonic_time() - t0);
}

static void cb_exec(unsigned int idx, void *udata)
{
    Fn *f = udata;

    if (!triggered) {
        f->before++;
        return;
    }
    if (!f->after) {
        f->first_after_us = g_get_monotonic_time() - t0;
    }
    f->after++;
}

static void cb_trigger(unsigned int idx, void *udata)
{
    if (trigger_seen) {
        return;
    }
    trigger_seen = 1;
    triggered = 1;
    trigger_us = g_get_monotonic_time() - t0;
    fprintf(out, "%" PRId64 " trigger pc=0x%" PRIx64 "\n", trigger_us,
            trigger_pc);
    fflush(out);
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);

    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t pc = qemu_plugin_insn_vaddr(insn);
        Fn *f;

        if (trigger_pc && pc == trigger_pc) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, cb_trigger, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
        if (trace_pc && pc == trace_pc) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, cb_trace, QEMU_PLUGIN_CB_NO_REGS, NULL);
        }
        f = g_hash_table_lookup(fns, &pc);
        if (f) {
            qemu_plugin_register_vcpu_insn_exec_cb(
                insn, cb_exec, QEMU_PLUGIN_CB_NO_REGS, f);
        }
    }
}

static void summary(gpointer key, gpointer value, gpointer data)
{
    Fn *f = value;

    fprintf(out, "count pc=0x%" PRIx64 " before=%" PRIu64 " after=%" PRIu64
            " first_after_us=%" PRId64 "\n",
            f->pc, f->before, f->after, f->first_after_us);
}

static void at_exit(qemu_plugin_id_t id, void *p)
{
    if (out) {
        fprintf(out, "# trigger_pc=0x%" PRIx64 " seen=%d at_us=%" PRId64 "\n",
                trigger_pc, trigger_seen, trigger_us);
        g_hash_table_foreach(fns, summary, NULL);
        fflush(out);
        if (out != stderr) {
            fclose(out);
        }
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,
                                           const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *list = NULL, *path = NULL;
    FILE *lf;

    t0 = g_get_monotonic_time();
    out = stderr;
    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "funcs=")) {
            list = argv[i] + 6;
        } else if (g_str_has_prefix(argv[i], "out=")) {
            path = argv[i] + 4;
        } else if (g_str_has_prefix(argv[i], "trigger=")) {
            trigger_pc = g_ascii_strtoull(argv[i] + 8, NULL, 0);
        } else if (g_str_has_prefix(argv[i], "trace=")) {
            trace_pc = g_ascii_strtoull(argv[i] + 6, NULL, 0);
        }
    }
    if (!list) {
        fprintf(stderr, "z63m4count: funcs=<file> is required\n");
        return -1;
    }
    fns = g_hash_table_new(g_int64_hash, g_int64_equal);
    lf = fopen(list, "r");
    if (!lf) {
        fprintf(stderr, "z63m4count: cannot open %s\n", list);
        return -1;
    }
    for (;;) {
        char line[128];
        char *s;
        uint64_t pc;

        if (!fgets(line, sizeof(line), lf)) {
            break;
        }
        s = g_strstrip(line);
        if (!*s || *s == '#') {
            continue;
        }
        pc = g_ascii_strtoull(s, NULL, 0);
        if (!pc) {
            continue;
        }
        Fn *f = g_new0(Fn, 1);

        f->pc = pc;
        g_hash_table_insert(fns, &f->pc, f);
    }
    fclose(lf);
    if (path) {
        out = fopen(path, "w");
        if (!out) {
            fprintf(stderr, "z63m4count: cannot write %s\n", path);
            return -1;
        }
    }
    if (trigger_pc) {
        triggered = 0;
    }
    fprintf(out, "# %u functions, trigger 0x%" PRIx64 " trace 0x%" PRIx64 "\n",
            g_hash_table_size(fns), trigger_pc, trace_pc);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
