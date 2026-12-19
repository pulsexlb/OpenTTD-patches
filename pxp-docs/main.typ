#!/usr/bin/env -S typst compile --features bundle,html --format bundle
#import "@preview/haita:0.4.0": *
#book(
  html-renderer: new-hamber.html-renderer,
  base-url: "https://pulsexlb.github.io/OpenTTD-PXPatch-Docs/",
  tree: (
    [= PX-Patch Docs
    OpenTTD - http://www.openttd.org/ - with additional patches],
    chapter("index", content: include "index.typ"),
    chapter(
      "en/",
      content: include "content-en/index.typ",
      children: (
        chapter(
          "en/dechoule",
          content: include "content-en/decouple/index.typ",
          children: (
            chapter(
              "en/decouple/simple-decouple",
              content: include "content-en/decouple/simple-decouple.typ",
            ),
            chapter(
              "en/decouple/decouple-operation",
              content: include "content-en/decouple/decouple-operation.typ",
            ),
            chapter(
              "en/decouple/decouple-passenger",
              content: include "content-en/decouple/decouple-passenger.typ",
            ),
          )
        ),
        chapter(
          "en/couple",
          content: include "content-en/couple/index.typ",
          children: (
            chapter(
              "en/couple/simple-couple",
              content: include "content-en/couple/simple-couple.typ",
            ),
            chapter(
              "en/couple/couple-operation",
              content: include "content-en/couple/couple-operation.typ",
            ),
            chapter(
              "en/couple/cross-company-couple",
              content: include "content-en/couple/cross-company-couple.typ",
            ),
          )
        ),
        chapter(
          "en/airport",
          content: include "content-en/airport/index.typ",
          children: (
            chapter(
              "en/airport/runway",
              content: include "content-en/airport/aircraft-runway.typ",
            ),
          )
        ),
        chapter(
          "en/underground",
          content: include "content-en/underground/index.typ",
          children: (
            chapter(
              "en/underground/view",
              content: include "content-en/underground/view.typ",
            ),
            chapter(
              "en/underground/build",
              content: include "content-en/underground/build.typ",
            ),
          )
        ),
        chapter(
          "en/pass-flow-ticket",
          content: include "content-en/pass-flow-ticket/index.typ",
          children: (
            chapter(
              "en/pass-flow-ticket/principle",
              content: include "content-en/pass-flow-ticket/ticket-principle.typ",
            ),
            chapter(
              "en/pass-flow-ticket/settings",
              content: include "content-en/pass-flow-ticket/ticket-settings.typ",
            ),
            chapter(
              "en/pass-flow-ticket/query",
              content: include "content-en/pass-flow-ticket/ticket-query.typ",
            ),
            chapter(
              "en/pass-flow-ticket/fares",
              content: include "content-en/pass-flow-ticket/ticket-fares.typ",
            ),
          )
        ),
        chapter(
          "en/orderlist",
          content: include "content-en/orderlist/index.typ",
          children: (
            chapter(
              "en/orderlist/orderlist-edit",
              content: include "content-en/orderlist/orderlist-edit.typ",
            ),
            chapter(
              "en/orderlist/orderlist-vehicle",
              content: include "content-en/orderlist/orderlist-vehicle.typ",
            ),
          )
        ),
        chapter(
          "en/veh-carry",
          content: include "content-en/carry-vehicles/index.typ",
          children: (
            chapter(
              "en/veh-carry/orders",
              content: include "content-en/carry-vehicles/orders.typ",
            ),
            chapter(
              "en/veh-carry/cross-company",
              content: include "content-en/carry-vehicles/cross-comp.typ",
            ),
          )
        ),
        chapter(
          "en/off-map",
          content: include "content-en/ext-connect/index.typ",
          children: (
            chapter(
              "en/off-map/cities",
              content: include "content-en/ext-connect/ext-city.typ",
            ),
            chapter(
              "en/off-map/vehicles",
              content: include "content-en/ext-connect/veh-off-map.typ",
            ),
            chapter(
              "en/off-map/settings",
              content: include "content-en/ext-connect/settings.typ",
            ),
          )
        ),
        chapter(
          "en/bluepoint",
          content: include "content-en/bluepoint/index.typ",
        ),
        chapter(
          "en/auto-yield",
          content: include "content-en/auto-yield/index.typ",
        ),
        chapter(
          "en/other-options",
          content: include "content-en/options/index.typ",
          children: (
            chapter(
              "en/other-options/bridge-diagonal-station",
              content: include "content-en/options/bridge-diagonal-station.typ",
            ),
            chapter(
              "en/other-options/enable-depot",
              content: include "content-en/options/enable-depot.typ",
            ),
            chapter(
              "en/other-options/service-number",
              content: include "content-en/options/service-number.typ",
            ),
            chapter(
              "en/other-options/invite-code-alive",
              content: include "content-en/options/invite-code-alive.typ",
            ),
            chapter(
              "en/other-options/rainy",
              content: include "content-en/options/rainy.typ",
            ),
          )
        ),
      ),
    ),
    divider(),
    chapter(
      "zh/",
      content: include "content-zh/index.typ",
      children: (
        chapter(
          "zh/dechoule",
          content: include "content-zh/decouple/index.typ",
          children: (
            chapter(
              "zh/decouple/simple-decouple",
              content: include "content-zh/decouple/simple-decouple.typ",
            ),
            chapter(
              "zh/decouple/decouple-operation",
              content: include "content-zh/decouple/decouple-operation.typ",
            ),
            chapter(
              "zh/decouple/decouple-passenger",
              content: include "content-zh/decouple/decouple-passenger.typ",
            ),
          )
        ),
        chapter(
          "zh/couple",
          content: include "content-zh/couple/index.typ",
          children: (
            chapter(
              "zh/couple/simple-couple",
              content: include "content-zh/couple/simple-couple.typ",
            ),
            chapter(
              "zh/couple/couple-operation",
              content: include "content-zh/couple/couple-operation.typ",
            ),
            chapter(
              "zh/couple/cross-company-couple",
              content: include "content-zh/couple/cross-company-couple.typ",
            ),
          )
        ),
        chapter(
          "zh/airport",
          content: include "content-zh/airport/index.typ",
          children: (
            chapter(
              "zh/airport/runway",
              content: include "content-zh/airport/aircraft-runway.typ",
            ),
          )
        ),
        chapter(
          "zh/underground",
          content: include "content-zh/underground/index.typ",
          children: (
            chapter(
              "zh/underground/view",
              content: include "content-zh/underground/view.typ",
            ),
            chapter(
              "zh/underground/build",
              content: include "content-zh/underground/build.typ",
            ),
          )
        ),
        chapter(
          "zh/pass-flow-ticket",
          content: include "content-zh/pass-flow-ticket/index.typ",
          children: (
            chapter(
              "zh/pass-flow-ticket/principle",
              content: include "content-zh/pass-flow-ticket/ticket-principle.typ",
            ),
            chapter(
              "zh/pass-flow-ticket/settings",
              content: include "content-zh/pass-flow-ticket/ticket-settings.typ",
            ),
            chapter(
              "zh/pass-flow-ticket/query",
              content: include "content-zh/pass-flow-ticket/ticket-query.typ",
            ),
            chapter(
              "zh/pass-flow-ticket/fares",
              content: include "content-zh/pass-flow-ticket/ticket-fares.typ",
            ),
          )
        ),
        chapter(
          "zh/orderlist",
          content: include "content-zh/orderlist/index.typ",
          children: (
            chapter(
              "zh/orderlist/orderlist-edit",
              content: include "content-zh/orderlist/orderlist-edit.typ",
            ),
            chapter(
              "zh/orderlist/orderlist-vehicle",
              content: include "content-zh/orderlist/orderlist-vehicle.typ",
            ),
          )
        ),
        chapter(
          "zh/veh-carry",
          content: include "content-zh/carry-vehicles/index.typ",
          children: (
            chapter(
              "zh/veh-carry/orders",
              content: include "content-zh/carry-vehicles/orders.typ",
            ),
            chapter(
              "zh/veh-carry/cross-company",
              content: include "content-zh/carry-vehicles/cross-comp.typ",
            ),
          )
        ),
        chapter(
          "zh/off-map",
          content: include "content-zh/ext-connect/index.typ",
          children: (
            chapter(
              "zh/off-map/cities",
              content: include "content-zh/ext-connect/ext-city.typ",
            ),
            chapter(
              "zh/off-map/vehicles",
              content: include "content-zh/ext-connect/veh-off-map.typ",
            ),
            chapter(
              "zh/off-map/settings",
              content: include "content-zh/ext-connect/settings.typ",
            ),
          )
        ),
        chapter(
          "zh/bluepoint",
          content: include "content-zh/bluepoint/index.typ",
        ),
        chapter(
          "zh/auto-yield",
          content: include "content-zh/auto-yield/index.typ",
        ),
        chapter(
          "zh/other-options",
          content: include "content-zh/options/index.typ",
          children: (
            chapter(
              "zh/other-options/bridge-diagonal-station",
              content: include "content-zh/options/bridge-diagonal-station.typ",
            ),
            chapter(
              "zh/other-options/enable-depot",
              content: include "content-zh/options/enable-depot.typ",
            ),
            chapter(
              "zh/other-options/service-number",
              content: include "content-zh/options/service-number.typ",
            ),
            chapter(
              "zh/other-options/invite-code-alive",
              content: include "content-zh/options/invite-code-alive.typ",
            ),
            chapter(
              "zh/other-options/rainy",
              content: include "content-zh/options/rainy.typ",
            ),
          )
        ),
      ),
    ),
    // you can also add arbitrary content
    [#link("https://github.com/pulsexlb/OpenTTD-patches")[GitHub]#linebreak()PX-Patch Docs - CC BY-NC-SA By PulseX#linebreak()Made with Haita.],
    // you can add more chapters afterwards.
  ),
)
