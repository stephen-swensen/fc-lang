# fanout

A Mandelbrot set rendered in the terminal by a pool of threads, with a live
progress bar. It shows FC's atomic read-modify-writes doing the three jobs
they are most often used for:

| Shared cell | Builtin | Job |
|---|---|---|
| `next_row` | `atomic_fetch_add` | **Work claiming.** Each thread takes the next unrendered row. Rows through the middle of the set cost thousands of times what the edges cost, so handing each thread a fixed band would leave most of them idle. |
| `rows_done`, `iterations` | `atomic_fetch_add` | **Shared counters.** Every thread adds to them and no addition is lost. |
| `iterations` | `atomic_exchange` | **Snapshot and reset.** Each tick the main thread swaps the count for zero, giving the work done since the last tick. A load followed by a store could lose what a worker added in between. |
| `costliest` | `atomic_compare_exchange` | **A running maximum**, by a compare-exchange loop. The cell is a bit-layout struct (`row` and `iters` in one `u64`), so the row and its cost change together. |

FC has no threads of its own; the workers are POSIX threads started through
an `extern` declaration of `pthread_create`.

## Running

```sh
./demos/fanout/run.sh       # one thread per CPU, up to 16
./demos/fanout/run.sh 1     # one thread, for comparison
```

The run ends with the time taken and how many rows each thread claimed. With
one thread per CPU the total is bounded by the costliest row, which one
thread renders alone. Linux only.
