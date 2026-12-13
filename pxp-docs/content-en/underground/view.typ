#title[The underground view]

= The underground toolbar

Opening the rail or road build toolbar also opens the `Underground construction` window next to it; you can also open it from the Landscaping menu on the main toolbar. After you place a portal, the view jumps to the elevation of that portal.

#figure(
  image("../../static/images/underground-tooltip.png", width: 50%),
)

#table(
  columns: 2,
  [*Button*], [*Action*],
  [`Surface`], [Return to the surface],
  [Pick height], [Click ground or a portal to jump to that elevation],
  [Up/down arrows], [Change elevation by 50 m each time],
  [`Height…`], [Enter the rail elevation, in multiples of 50 m],
)

= The underground view

The underground view draws only the track, platforms, signals and vehicles of the current layer. When you follow a vehicle into a portal, the view drops to the elevation it is driving at.

Legacy tunnels are drawn as lines.

With `Show tunnels and underground rail` enabled in the settings, tunnels and underground rail are also drawn when you zoom out into map mode; blue lines mark separately laid underground track and non-straight tunnels.

#figure(
  image("../../static/images/underground-view.png", width: 80%),
)
