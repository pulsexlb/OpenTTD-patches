#title[Setting Fares]

Fares have three levels; a level with no value set follows the level above, and when none is set the original game fare is used:

+ *Company fare table:* opened from the company finances window; applies to all routes.
+ *Plan fares:* opened from the order list window; applies only to that order list.
+ *Individual vehicle fare table:* opened from the vehicle details window; applies only to that train.

#figure(
  image("../../static/images/tickets-passenger-fares.png", width: 40%),
)

= Using the window

- *Changing a value:* click a slider to adjust the fare, or click the value on the right to enter it directly.
- *Restoring inheritance from the level above:* clears the value at this level so it follows the level above again; at the company level this is shown as `Use game default`.
- *Test distance / estimated fare per person:* set a distance to preview the fare per passenger for that distance. The estimate uses the 1× speed of `Passenger fare reference pace` and includes the distance decay, so it is the base fare for that distance at these rates; the settled fare is adjusted up or down by the service's measured speed.
- *Save as template / Apply template:* only available in the `Plan fares` window; a set of fares can be saved as a fare template and applied to other order lists, and saving under an existing name overwrites the original template.

= Revenue sharing and deductions

Cross-company through tickets are split by leg: each leg is converted at the fare level of its operating company, and the delivering company receives the remainder.

When a timetabled service arrives late, the fare is deducted linearly with the lateness, possibly down to a negative value; the strength is controlled by `Passenger fare late penalty factor`.

= Relationship with locked through fares

The values in the window are the pricing; they are only used as the actual settled fare after `Lock fares to the final passenger destination` is enabled. When it is not enabled, passengers can still buy seats for specific services, but revenue follows the vanilla rules of settlement by distance and transport time.
