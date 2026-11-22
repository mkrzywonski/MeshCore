# Trusted Clock Source (Repeaters)

A repeater can keep its clock right by following another node that you trust. Name that node once with
`set clock.source <public key>`; from then on, whenever the repeater receives a packet from it that carries a
timestamp, it sets its own clock forward to match.

## Why

MeshCore has no network time. Each node keeps its own clock, and other nodes use its timestamps to reject
replays: an advert is ignored unless it's newer than the last one heard from the same node.

Most repeater boards have no battery-backed clock chip. When such a repeater reboots (a firmware update, a
brown-out on a solar node), its clock restarts at a fixed date in 2024. Nodes that already know it then ignore
its adverts as stale, so it drops out of contact lists and maps until someone runs `clock sync` or `time`.
It still forwards traffic, so the mesh keeps working, but the node is effectively invisible to its neighbours.

With a clock source set, the repeater fixes its clock as soon as it hears the source again: usually at the
source's next advert, or straight away if someone sends an advert from it.

## What counts as a timestamp from the source

Only timestamps that provably come from the source's key:

- its **adverts**, which are signed (but not *shared* copies of them: an app's "share contact" re-sends the
  original advert with its old timestamp, which could set a just-rebooted repeater's clock days or weeks back)
- **logins**, **requests** and **CLI messages** it sends to this repeater, which are encrypted with a key only
  the source and this repeater can compute
- **direct messages to the [repeater bot](repeater_bot.md)**, when the bot is built in

A good source is a nearby repeater that rarely reboots and whose clock you keep right, for example one on mains
power. A companion works too, but companions only advertise when their owner asks them to.

## Limits

The repeater first checks whether its own clock is set at all. A clock earlier than the date its firmware was built
can't be right, so it counts as **unset**. That's the normal state right after the first boot of this firmware on a
board without a clock chip. After later reboots the clock is usually **restored** from the
[saved clock floor](#saved-clock-floor) instead: about right, but behind by however long the repeater was off.

| This repeater's clock | Source's time | What happens |
|---|---|---|
| **Unset** or **restored** | Earlier than the saved floor (or the build time, if none is saved) | Rejected: an old packet, replayed |
| **Unset** or **restored** | From the floor up to about 10 years after it | Clock jumps to the source's time, however far that is |
| **Restored** | Within 5 s of the restored clock | The restored time was right: confirmed, nothing to do |
| Set | Ahead by less than 5 s | Ignored: that's just the time the packet spent in transit |
| Set | Ahead by 5 s to 7 days | Clock steps forward to the source's time |
| Set | Ahead by more than 7 days | Rejected (counted in `get clock.source`) |
| Either | Behind | Ignored: the clock never goes backwards |

- **Unset or restored clock:** after a reboot the clock is behind by an unknown amount (years, if unset), so there's
  no step limit until it's set. This is what lets a repeater recover by itself, even after weeks off.
- **7-day limit, once set:** protects against a source that was set far into the future by mistake. A clock can't be
  wound back except by `clkreboot`, so following such a source would be hard to undo.
- **Forward only:** the mesh only needs each node's timestamps to keep increasing, and going backwards would make
  other nodes ignore this one. It also means old packets from the source, replayed by someone else, can't move the
  clock.
- **Saved floor:** while the clock is unset or restored, forward-only alone wouldn't stop a replayed old advert
  from the source (adverts are public and easy to record). The floor does: nothing older than the last time this
  repeater knew is accepted.

## Saved clock floor

Independently of the clock source, the repeater saves its time to flash (`/clock_floor`, 4 bytes): with every advert
it sends, at least hourly, and whenever the clock is set (`time`, `clock sync`, a clock-source step). The time is
only saved once the clock is set (later than the firmware's build time).

- **At boot**, a clock earlier than the saved time (a board without a clock chip) is set to one second past it. The
  repeater's first advert is then newer than the last one other nodes saw from it, so they don't ignore it, even
  with no clock source. Its clock is still behind by however long it was off, until the source, `clock sync` or
  `time` sets it.
- **Never earlier:** the clock source never accepts a time earlier than the saved one (see the table above).
- **Flash wear** is negligible: about one small write an hour, on a wear-levelled file system.
- **Boards with a clock chip** keep their time over a reboot, so the floor is saved but never needed.
- **Way back:** if the clock was ever set far into the future by mistake, the floor would keep it there.
  `clkreboot` (reset the clock to 2024 and reboot) deletes the floor too, so the clock can then be set again;
  `erase` deletes it as well.

`get clock.floor` shows it:

```
> 14:03 - 22/11/2026 UTC, clock restored from it at boot (not yet confirmed)
```

"Not yet confirmed" goes away when the clock source's time is heard (whether it steps the clock or matches it), or
an admin sets the time.

## Commands

| Command | |
|---|---|
| `set clock.source <64 hex chars>` | Follow this node's clock. Needs the full public key. Saved to flash (`/clock_src`), so it survives reboots and firmware updates. |
| `set clock.source off` | Stop following a clock source and delete the saved key. |
| `get clock.source` | The source's key (first 8 bytes), when it was last heard and how its clock compared, how often the clock was stepped and by how much, and how many steps were rejected. |

Example status:

```
> 61EF26624E42BA51... heard 13:57 (advert, diff +0s), stepped 1x, last +78375737s at 13:57
```

`diff` is the source's clock minus this repeater's at that moment. After a step it's 0; afterwards it's normally a
few seconds negative, because packets take time to arrive.

## Tips

- After a reboot, sending an advert from the source (from the app, or `advert` on its console) fixes this
  repeater's clock within seconds.
- Choose a source this repeater hears directly or reliably. Adverts that have to travel several hops arrive less
  often.
- If the source itself has no clock chip and both lose power, neither has the right time until one of them is set
  with `clock sync` or `time`; the other then follows.
