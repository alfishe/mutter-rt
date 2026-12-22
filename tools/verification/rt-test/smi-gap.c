/*
 * smi-gap: how often and for how long the CPUs stop under the OS.
 *
 *   smi-gap [-t SECONDS] [-g GAP_US] [-m STOP_US] [-c CPU,CPU,..] [-i REPORT_S]
 *           [-l LOG]
 *
 * One thread per CPU spins on CLOCK_MONOTONIC and records every gap longer
 * than GAP_US (default 20). A gap that every watched CPU sees at the same
 * time is a stop of the whole machine: a System Management Interrupt (SMI)
 * takes all CPUs into firmware (SMM), invisible to the OS, so no trace of
 * the kernel shows it. A gap only one CPU sees is local: an interrupt or
 * another task preempting the spinner. Simultaneous gaps shorter than
 * STOP_US (default 100) are counted apart: timer interrupts that hit every
 * CPU at the same tick look like that (a short SMI too; the SMI counter
 * tells). Default CPUs: one per socket (not
 * CPU 0); give CPUs on different sockets, a stop seen on all of them is not
 * the OS. With /dev/cpu/N/msr readable (root, msr module) it also reads the
 * CPU's SMI counter (MSR 0x34) as a cross-check.
 *
 * Read-only; costs one busy CPU per watched CPU for the run (default 30 s).
 * stdout: a summary line every REPORT_S (default 5) and a final report.
 * LOG (optional): one line per event,
 *   STOP <start_ns CLOCK_MONOTONIC> <duration_us>
 *   SHORT <start_ns> <duration_us>       (simultaneous, < STOP_US)
 *   LOCAL <cpu> <start_ns> <duration_us>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_CPUS 64
#define MAX_GAPS (1 << 20)
#define SETTLE_NS 50000000LL /* gaps older than this are final on all CPUs */

typedef struct { int64_t start, end; } Gap;

typedef struct {
  int cpu;
  pthread_t thread;
  Gap *gaps;
  atomic_long n_gaps;
  long cursor;        /* first gap not yet classified */
  unsigned char *used;
  int msr_fd;
  uint64_t smi0;
} Watch;

static Watch watch[MAX_CPUS];
static int n_watch;
static int64_t gap_ns = 20000, min_stop_ns = 100000, end_ns;
static atomic_int stop_spinning;

static int64_t
now_ns (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *
spin (void *data)
{
  Watch *w = data;
  cpu_set_t set;
  int64_t prev, t;

  CPU_ZERO (&set);
  CPU_SET (w->cpu, &set);
  if (pthread_setaffinity_np (pthread_self (), sizeof set, &set) != 0)
    {
      fprintf (stderr, "smi-gap: cannot pin to CPU %d\n", w->cpu);
      exit (1);
    }
  prev = now_ns ();
  while (!atomic_load_explicit (&stop_spinning, memory_order_relaxed))
    {
      t = now_ns ();
      if (t - prev > gap_ns)
        {
          long n = atomic_load_explicit (&w->n_gaps, memory_order_relaxed);
          if (n < MAX_GAPS)
            {
              w->gaps[n] = (Gap) { prev, t };
              atomic_store_explicit (&w->n_gaps, n + 1, memory_order_release);
            }
        }
      prev = t;
    }
  return NULL;
}

static int
read_smi_count (Watch *w, uint64_t *count)
{
  return w->msr_fd >= 0 &&
         pread (w->msr_fd, count, sizeof *count, 0x34) == sizeof *count;
}

/* statistics over the whole run */
static int64_t *stop_start, *stop_len;
static long n_stops, n_short, n_short_reported, n_local, n_local_reported;
static FILE *log_file;

static int
cmp64 (const void *a, const void *b)
{
  int64_t x = *(const int64_t *) a, y = *(const int64_t *) b;

  return x < y ? -1 : x > y;
}

/* classify gaps that ended before HORIZON on every CPU */
static void
classify (int64_t horizon)
{
  Watch *w0 = &watch[0];
  long n0 = atomic_load_explicit (&w0->n_gaps, memory_order_acquire);
  long navail[MAX_CPUS];
  int j;

  for (j = 0; j < n_watch; j++)
    navail[j] = atomic_load_explicit (&watch[j].n_gaps, memory_order_acquire);

  for (; w0->cursor < n0 && w0->gaps[w0->cursor].end < horizon; w0->cursor++)
    {
      Gap g = w0->gaps[w0->cursor];
      int64_t s = g.start, e = g.end;
      long match[MAX_CPUS];
      int all = n_watch > 1;

      for (j = 1; j < n_watch && all; j++)
        {
          Watch *w = &watch[j];
          long k;

          match[j] = -1;
          for (k = w->cursor; k < navail[j] && w->gaps[k].start < g.end; k++)
            if (!w->used[k] && w->gaps[k].end > g.start)
              {
                match[j] = k;
                break;
              }
          if (match[j] < 0)
            all = 0;
        }
      if (all)
        {
          for (j = 1; j < n_watch; j++)
            {
              Gap h = watch[j].gaps[match[j]];
              watch[j].used[match[j]] = 1;
              if (h.start > s)
                s = h.start;
              if (h.end < e)
                e = h.end;
            }
          if (e - s >= min_stop_ns)
            {
              stop_start[n_stops] = s;
              stop_len[n_stops] = e - s;
              n_stops++;
            }
          else
            n_short++;
          if (log_file)
            fprintf (log_file, "%s %lld %lld\n",
                     e - s >= min_stop_ns ? "STOP" : "SHORT", (long long) s,
                     (long long) ((e - s) / 1000));
        }
      else
        {
          w0->used[w0->cursor] = 1;
          n_local++;
          if (log_file)
            fprintf (log_file, "LOCAL %d %lld %lld\n", w0->cpu,
                     (long long) g.start, (long long) ((g.end - g.start) / 1000));
        }
    }
  /* gaps of the other CPUs that are settled and matched nothing: local */
  for (j = 1; j < n_watch; j++)
    {
      Watch *w = &watch[j];
      int64_t settled = w0->cursor < n0 ? w0->gaps[w0->cursor].start : horizon;

      for (; w->cursor < navail[j] && w->gaps[w->cursor].end < settled &&
             w->gaps[w->cursor].end < horizon; w->cursor++)
        if (!w->used[w->cursor])
          {
            n_local++;
            if (log_file)
              fprintf (log_file, "LOCAL %d %lld %lld\n", w->cpu,
                       (long long) w->gaps[w->cursor].start,
                       (long long) ((w->gaps[w->cursor].end -
                                     w->gaps[w->cursor].start) / 1000));
          }
    }
  if (log_file)
    fflush (log_file);
}

static void
durations (long from, long to, int64_t *min, int64_t *p50, int64_t *p99,
           int64_t *max, int64_t *sum)
{
  long n = to - from, i;
  int64_t *d;

  *min = *p50 = *p99 = *max = *sum = 0;
  if (n <= 0)
    return;
  d = malloc (n * sizeof *d);
  for (i = 0; i < n; i++)
    {
      d[i] = stop_len[from + i];
      *sum += d[i];
    }
  qsort (d, n, sizeof *d, cmp64);
  *min = d[0];
  *p50 = d[n / 2];
  *p99 = d[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1];
  *max = d[n - 1];
  free (d);
}

static void
parse_cpus (const char *list)
{
  char *copy = strdup (list), *tok, *save = NULL;

  for (tok = strtok_r (copy, ",", &save); tok && n_watch < MAX_CPUS;
       tok = strtok_r (NULL, ",", &save))
    watch[n_watch++].cpu = atoi (tok);
  free (copy);
}

/* first CPU of each package, preferring CPUs other than 0 */
static void
default_cpus (void)
{
  int seen[256], n_seen = 0, cpu, pkg_of0 = -1;
  long ncpu = sysconf (_SC_NPROCESSORS_ONLN);

  for (cpu = 0; cpu < ncpu && n_watch < MAX_CPUS; cpu++)
    {
      char path[128];
      FILE *f;
      int pkg = -1, k, known = 0;

      snprintf (path, sizeof path,
                "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
      if (!(f = fopen (path, "r")))
        continue;
      if (fscanf (f, "%d", &pkg) != 1)
        pkg = -1;
      fclose (f);
      if (cpu == 0)
        {
          pkg_of0 = pkg;
          continue;
        }
      for (k = 0; k < n_seen; k++)
        known |= seen[k] == pkg;
      if (!known && n_seen < 256)
        {
          seen[n_seen++] = pkg;
          watch[n_watch++].cpu = cpu;
        }
    }
  (void) pkg_of0;
  if (n_watch == 1 && ncpu > 2)
    watch[n_watch++].cpu = ncpu - 1; /* one socket: still two CPUs */
}

int
main (int argc, char **argv)
{
  int seconds = 30, report_s = 5, opt, j, have_msr = 1;
  const char *log_path = NULL;
  int64_t start, next_report;
  long reported_from = 0;

  while ((opt = getopt (argc, argv, "t:g:m:c:i:l:h")) != -1)
    switch (opt)
      {
      case 't': seconds = atoi (optarg); break;
      case 'g': gap_ns = atoll (optarg) * 1000; break;
      case 'm': min_stop_ns = atoll (optarg) * 1000; break;
      case 'c': parse_cpus (optarg); break;
      case 'i': report_s = atoi (optarg); break;
      case 'l': log_path = optarg; break;
      default:
        fprintf (stderr, "usage: %s [-t SECONDS] [-g GAP_US] [-m STOP_US] [-c CPU,CPU,..] "
                 "[-i REPORT_S] [-l LOG]\n", argv[0]);
        return 2;
      }
  if (n_watch == 0)
    default_cpus ();
  if (log_path && !(log_file = fopen (log_path, "w")))
    {
      fprintf (stderr, "smi-gap: %s: %s\n", log_path, strerror (errno));
      return 1;
    }
  stop_start = calloc (MAX_GAPS, sizeof *stop_start);
  stop_len = calloc (MAX_GAPS, sizeof *stop_len);

  printf ("watching CPUs");
  for (j = 0; j < n_watch; j++)
    {
      char path[64];

      printf (" %d", watch[j].cpu);
      watch[j].gaps = malloc (MAX_GAPS * sizeof (Gap));
      watch[j].used = calloc (MAX_GAPS, 1);
      snprintf (path, sizeof path, "/dev/cpu/%d/msr", watch[j].cpu);
      watch[j].msr_fd = open (path, O_RDONLY);
      if (!read_smi_count (&watch[j], &watch[j].smi0))
        have_msr = 0;
    }
  printf (" for %d s, gaps > %lld us, stops >= %lld us%s\n", seconds,
          (long long) (gap_ns / 1000), (long long) (min_stop_ns / 1000),
          have_msr ? ", SMI counter readable" : ", no SMI counter (needs root)");
  if (n_watch < 2)
    printf ("one CPU only: stops and local gaps are not told apart\n");
  fflush (stdout);

  start = now_ns ();
  end_ns = start + seconds * 1000000000LL;
  for (j = 0; j < n_watch; j++)
    pthread_create (&watch[j].thread, NULL, spin, &watch[j]);

  next_report = start + report_s * 1000000000LL;
  while (now_ns () < end_ns)
    {
      int64_t mn, p50, p99, mx, sum;

      usleep (100000);
      classify (now_ns () - SETTLE_NS);
      if (now_ns () >= next_report)
        {
          durations (reported_from, n_stops, &mn, &p50, &p99, &mx, &sum);
          printf ("[%4.0f s] stops %ld (%.1f/s), us min/p50/max %lld/%lld/%lld, "
                  "stopped %.2f%% | short %ld, local gaps %ld\n",
                  (now_ns () - start) / 1e9, n_stops - reported_from,
                  (n_stops - reported_from) / (double) report_s,
                  (long long) (mn / 1000), (long long) (p50 / 1000),
                  (long long) (mx / 1000),
                  100.0 * sum / (report_s * 1e9), n_short - n_short_reported,
                  n_local - n_local_reported);
          fflush (stdout);
          reported_from = n_stops;
          n_local_reported = n_local;
          n_short_reported = n_short;
          next_report += report_s * 1000000000LL;
        }
    }
  atomic_store (&stop_spinning, 1);
  for (j = 0; j < n_watch; j++)
    pthread_join (watch[j].thread, NULL);
  classify (INT64_MAX);

  {
    int64_t mn, p50, p99, mx, sum;
    double run_s = (now_ns () - start) / 1e9;

    durations (0, n_stops, &mn, &p50, &p99, &mx, &sum);
    printf ("\n== %ld stops of all watched CPUs in %.1f s: %.2f/s, "
            "stopped %.3f%% of the time\n", n_stops, run_s,
            n_stops / run_s, 100.0 * sum / (run_s * 1e9));
    if (n_stops)
      printf ("   duration us: min %lld, p50 %lld, p99 %lld, max %lld\n",
              (long long) (mn / 1000), (long long) (p50 / 1000),
              (long long) (p99 / 1000), (long long) (mx / 1000));
    if (n_stops > 2)
      {
        long n = n_stops - 1, i;
        int64_t *iv = malloc (n * sizeof *iv);

        for (i = 0; i < n; i++)
          iv[i] = stop_start[i + 1] - stop_start[i];
        qsort (iv, n, sizeof *iv, cmp64);
        printf ("   interval ms: min %.3f, p50 %.3f, max %.3f%s\n",
                iv[0] / 1e6, iv[n / 2] / 1e6, iv[n - 1] / 1e6,
                iv[n - 1] - iv[0] < 1000000 ? " (periodic: a timer)" : "");
        free (iv);
      }
    printf ("   short simultaneous gaps (< %lld us, mostly timer ticks): %ld\n",
            (long long) (min_stop_ns / 1000), n_short);
    printf ("   local gaps (one CPU only: interrupts, preemption): %ld\n", n_local);
    if (have_msr)
      for (j = 0; j < n_watch; j++)
        {
          uint64_t c;
          if (read_smi_count (&watch[j], &c))
            printf ("   CPU %d SMI counter: +%llu\n", watch[j].cpu,
                    (unsigned long long) (c - watch[j].smi0));
        }
  }
  if (log_file)
    fclose (log_file);
  return 0;
}
