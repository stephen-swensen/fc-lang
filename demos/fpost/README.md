# fpost

A lock-free mailbox. Producer threads post messages to one consumer through
a fixed pool of 64 slots, without a lock, and the consumer checks that every
message arrives exactly once, in the order its producer posted it, with an
intact payload.

The slots are linked by index, and two lock-free stacks share the links:

- **The free list.** Producers pop an empty slot to fill, and the consumer
  pushes each slot back once it has read it. Both are
  `atomic_compare_exchange` loops on the stack's head. Several threads pop at
  once, which raises the *ABA problem*: between one thread's load of the head
  and its compare-exchange, others can pop that slot, pop the next, and push
  the first back, leaving a head that compares equal but has a different slot
  below it. So the head is a bit-layout struct, a slot index and a tag in one
  `u32`, and every pop bumps the tag.
- **The mailbox.** Producers push filled slots with a compare-exchange loop.
  The consumer takes the whole stack at once with `atomic_exchange`, swapping
  in an empty head, then reverses what it took to restore posting order.

Each producer counts its failed compare-exchanges and its waits on an empty
pool privately, and adds them to shared totals with `atomic_fetch_add` when it
finishes. The pattern follows the spec's lock-free stack (§Atomics & Memory
Model, "Several writers"). The producers are started and joined with
`std::thread`.

## Running

```sh
./demos/fpost/run.sh        # 4 producers
./demos/fpost/run.sh 8      # up to 8
```

It reports the message rate, how many messages the consumer took per
exchange, and how often a compare-exchange had to retry. It exits 1 with a
`FAILED:` line if a message is lost, repeated, reordered or corrupted.

A 16-bit tag repeats after 65,536 pops. A thread would have to stall across
exactly that many pops between its load and its compare-exchange for the tag
to miss a change.
