#title[Bridge Deck Platforms and Diagonal Rail Stations]

#figure(
  image("../../static/images/complex-station.png", width: 80%),
)

= Bridge deck platforms

Both the rail and road station windows have a `Bridge deck platform` button. Once it is enabled, stations can be built directly on bridge decks: for rail, drag a rectangle to cover several parallel railway bridges at the same height, nearby platforms join automatically, and holding Ctrl lets you choose whether to join or build separately; for road, drag along the deck to build a drive-through stop, and if there is not enough room it reports `The bridge deck has no room for a stop between its ramps`.

= Diagonal rail stations

The `Diagonal track` button in the rail station window (available for the default station type only) lays diagonal platforms: drag along an existing horizontal or vertical straight track to lay them track by track; with no suitable track it reports `Select a straight horizontal or vertical rail track`. When removing, selecting `Diagonal track` removes track by track, while the ordinary platform orientation selects an area; hold Ctrl to remove the selected platform tracks as well.
