#title[The Ticket Search Window]

The `Ticket search` window is used to view the existing services, times, remaining seats, and fares between two stations; it is for lookup only, and neither reserves seats nor sells tickets.

Click the ticket icon in the upper right of the toolbar to open the ticket search window.

= Search conditions

- *From / To:* choose from the drop-down list (you can type to filter), or click `Map` to pick the stations on the map; `<->` swaps the two ends.
- *Departure time:* `Depart from now`, or depart after 30, 60, or 120 minutes.
- *Filter:* `All routes` sorts by number of transfers and arrival time; `Direct` keeps only options that use a single train all the way; `Transfers` keeps only options that require changing trains; `Earliest arrival` sorts by arrival time.
- *Available only:* keeps only options that still have seats.

After changing the conditions you need to click `Search`; the window first shows `Searching passenger services…`, and when finished shows `N itineraries · Updated …` above the list. The results do not refresh automatically; after services change you need to search again.

= The results list

#figure(
  image("../../static/images/tickets-search-window.png", width: 80%),
)

Each option occupies one row:

#table(
  columns: 2,
  [*Column*], [*Content*],
  [Service], [For direct journeys, the service taken; for journeys with transfers, the service of the first leg],
  [From / To], [The two ends of the option],
  [Departure / Arrival], [The departure and arrival times],
  [Duration], [The total time of the whole journey],
  [Seats available], [The smallest number of free seats among the sections travelled],
  [Fare per person], [The fare for one passenger],
)

Rows are labelled `Direct` or `N transfers`. When a route is only connected on the passenger flow map and the services cannot be confirmed, it shows `Passenger network route` and `Route exists; departure and connection times unconfirmed`.

= Expanding an option

Click a row to expand it and view the leg details: the carrying service of each leg, the boarding and alighting stations and the transfer waiting time, and the remaining tickets of that leg (`N seats`, `~ N seats (cycle estimate)`, `Sold out`, `Ticket sales off`). Options whose times match completely are labelled `Verified itinerary`; those where only the services of each section can be determined are labelled `Candidate services · times pending` and `Connection unconfirmed`; where only the service number changes mid-journey without passengers getting off, it shows `Continues as … · stay aboard`.

When an option is expanded, the route is also drawn on the map, with the service and transfer waiting time annotated next to the boarding, alighting, and transfer stations.

#figure(
  image("../../static/images/tickets-search-window-detail.png", width: 80%),
)

Remaining seats are only a snapshot at the time of the search; seats are checked again by the station when tickets are issued and at transfers. Fares are likewise calculated from the fare settings and decay parameters at the time of the search, so changing the settings requires a new search.
