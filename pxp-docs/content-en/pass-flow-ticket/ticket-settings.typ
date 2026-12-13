#title[Settings]

All the options of the ticket system are on the `Environment` → `Cargo distribution` page of the settings window, split into the ticket switches and the fare calculation.

= Ticket system

#table(
  columns: 2,
  [*Option*], [*Description*],
  [Cargo distribution], [Must not be `Manual`; the ticket system only applies to automatically distributed passengers],
  [Enable ticket sales], [Passengers buy seats for specific services; this is the master switch of the whole system],
  [Lock fares to the final passenger destination], [The fare is locked to the final destination when the first ticket is issued; transfers add no extra charge],
)

= Fare calculation

#table(
  columns: 2,
  [*Option*], [*Description*],
  [Passenger fare reference pace], [The travel time per tile at which the speed multiplier is 1×; 32 by default],
  [Passenger fare speed scaling], [`Square root` or `Linear`; how the average speed affects the fare],
  [Passenger fare distance decay threshold], [Distance beyond which the marginal fare is reduced; 200 tiles by default, 0 disables it],
  [Passenger fare distance decay rate], [The reduction applied beyond the threshold; 50% by default, 0% disables it],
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

== Fare calculation parameters

`Passenger fare reference pace` defines “1× speed”: the larger the value, the slower the reference pace, so the same train counts as faster and fares rise overall. It is also used to estimate the time of services without measured travel time.

With `Passenger fare speed scaling` set to `Square root` the fare grows with the square root of the average speed, flattening the income of fast long-distance services; with `Linear` it scales directly with the speed ratio, so fast trains earn more.

`Passenger fare distance decay threshold` and `Passenger fare distance decay rate` work together: distance beyond the threshold is reduced by the decay rate before it is priced, keeping the fares of extremely long routes in check. Setting either value to 0 disables the decay.

`Passenger fare late penalty factor` applies to services with a timetable: on late arrival the fare is deducted linearly with the lateness, possibly down to a negative value; the larger the value, the larger the deduction.

