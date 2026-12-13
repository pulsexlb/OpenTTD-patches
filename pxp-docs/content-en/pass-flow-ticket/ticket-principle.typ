#title[How the Ticket System Works]

= Service forecasting and choice

Based on each train's orders, the station works out all services within a certain period in the future, then picks the best option for every waiting passenger: options with too little transfer time (at least 10 minutes) or too many transfers (3 at most) are excluded first, then a margin is given relative to the fastest arrival time (15 minutes or a quarter of the journey time for direct journeys, 8 minutes or a tenth of the journey time for journeys with transfers), and within the margin options with fewer transfers and shorter distance are preferred. After `Lock fares to the final passenger destination` is enabled, the fare is also taken into account: taking the default fare for the straight-line distance between the two stations as the baseline, each fare band higher is equivalent to arriving 10 minutes or a quarter of the journey time later.

The more complete the orders and timetables, the more accurate the calculated departure and arrival times; services without a timetable can only be estimated from their running cycle, and are shown as `Time pending` or `Rail arrival time to be estimated`, with the fare also marked `Pending fare (est.)`.

= Fare calculation

A fare is calculated from the fare per tile, the effective distance, and a speed factor; the cargo payment aging of the vehicle is also factored in:

*Fare ≈ fare per tile × effective distance × speed factor*

The distance is what the service actually travels according to its orders. Beyond `Passenger fare distance decay threshold` (200 tiles by default) the excess distance is reduced by `Passenger fare distance decay rate` (50% by default) before it is counted, which gives the effective distance: the marginal income of very long routes falls, while the total fare still rises with distance. Setting either value to 0 disables the decay.

The speed factor compares the average travel speed with `Passenger fare reference pace` (32 ticks/tile by default), and `Passenger fare speed scaling` decides how it is applied: with `Square root` (the default) four times the speed only yields twice the fare, flattening the income of fast long-distance services; with `Linear` the fare scales directly with speed. The reference pace is also the estimate used for services without measured travel time, whose fares are marked `Pending fare (est.)`.

Through tickets are summed leg by leg: each leg computes its own effective distance and speed factor, and these are added to give the fare of the whole journey.

= Seats and ticket issuing

Seats are sold by section: the same seat can be sold to different passengers on different sections, and the remaining tickets depend on the section travelled. Ticket sales run in batches in the background, so on a newly opened route passengers briefly show as `Awaiting tickets`; when a train arrives at the station the station issues the tickets together, passengers holding tickets board first, and the remaining seats are available to passengers without tickets, who are settled according to the actual transport. Aircraft and ships also reserve seats; buses do not reserve seats in advance.

= Ticket status

After the ticket system is enabled, the passenger list in the station window is grouped by `Ticket status / departing service`:

#table(
  columns: 2,
  [*Group*], [*Description*],
  [Awaiting tickets], [Waiting for the station to issue tickets],
  [Waiting for a connection], [Already at the transfer station, waiting for the next leg to be ticketed],
  [Ticketed departures], [The ticket already states the service and the alighting station],
  [Reserved for loading], [The train is boarding at the platform; these passengers are confirmed to board],
  [Travelling without reservations], [Ordinary waiting passengers when the ticket system is not enabled],
)

#figure(
  image("../../static/images/tickets-station.png", width: 80%),
)

The following situations invalidate a ticket, and the passenger goes back to waiting for a new ticket:

- The train has departed: `awaiting rebooking (service departed)`
- The orders were modified, the stop was skipped, or the service number changed: `awaiting rebooking (service changed)`
- The previous leg arrived late and the connection was missed: `waiting for a connecting service`
- The seats for the travelled section are sold out: `waiting list (no seats for this section)`

When the locomotive is changed or the service number changes mid-journey without passengers having to get off, the ticket remains valid and is not charged again. Passenger entries in the station window show the alighting station, the planned connecting service, the estimated departure time, as well as `Locked through fare` and `Ticket distance`.
