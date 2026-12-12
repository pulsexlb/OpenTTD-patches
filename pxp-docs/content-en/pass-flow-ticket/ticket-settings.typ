#title[Settings]

= Options overview

The `Environment` → `Cargo distribution` page of the settings window contains all the options related to the ticket system:

#table(
  columns: 2,
  [*Option*], [*Description*],
  [Cargo distribution], [Must not be `Manual`; the ticket system only applies to automatically distributed passengers],
  [Enable ticket sales], [Passengers buy seats for specific services; this is the master switch of the whole system],
  [Lock fares to the final passenger destination], [The fare is locked to the final destination when the first ticket is issued; transfers add no extra charge],
  [Passenger fare late penalty factor], [Deducts from the fare on late arrival; set to 0 to disable the penalty],
)

#figure(
  image("../../static/images/tickets-settings.png", width: 80%),
)

= Option explanations

== Cargo distribution

Must be an automatic distribution mode such as `Symmetric`, `Asymmetric`, or `Fixed final destination`. With `Manual`, passengers have no destination, stations do not sell tickets, and the passenger list shows `Travelling without reservations`.

== Enable ticket sales

Turning this off immediately releases all reserved seats; passengers go back to travelling without reservations, and locked through fares remain valid.

== Lock fares to the final passenger destination

When enabled, the fare is locked to the final destination when the passenger's first ticket is issued; transfers, locomotive changes, and service number changes mid-journey no longer add any charge, and revenue is settled when the passenger is delivered. When not enabled, passengers can still buy seats for specific services, but revenue follows the vanilla rules of settlement by distance and transport time, and the custom prices in the `Passenger fares` window do not take part in settlement.

== Passenger fare late penalty factor

Applies to services with a timetable: on late arrival the fare is deducted linearly with the lateness, possibly down to a negative value; the larger the value, the larger the deduction.
