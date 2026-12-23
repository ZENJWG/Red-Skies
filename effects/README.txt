Effekseer effects for the modern particle system (particle_system "modern", effekseer_effects on)
==================================================================================================

These effects are Crimson Skies' own, made for it from scratch. effects\src holds what they are made from. No
Effekseer sample effect or texture is used:

  src\make_textures.py  draws the textures (src\Texture) from noise. Needs Python with numpy and Pillow.
      smoke_flip.png    a puff of smoke rolling out and thinning. It is a volume of billowing noise lit by a high sun
                        (light marched through it, so the undersides sit in the puff's own shadow), seen through.
      fire_flip.png     a fireball's glowing gas cooling white-yellow, orange, deep red, then out (a blackbody ramp).
      spark.png, glow.png, ring.png, ring_distort.png (a refraction map), arc_flip.png (forked lightning)
  src\make_effects.py   writes the Effekseer 1.8 editor projects (src\<family>.efkproj)

build.bat turns each project into effects\<family>\<family>.efkefc with the Effekseer 1.8 editor (fetched into
vendor\effekseer\tool). It copies the textures and the project in beside the effect file. It makes them again
whenever a project or texture in src changes. To change an effect, edit make_effects.py and run it (and
make_textures.py for the textures), then run build.bat.

  explosion  a flash a few frames long, then a brief fireball of glowing gas (a third of a second) whose growth slows
             hard against the air as it cools, a dimmed orange glow. Sooty grey smoke as daylight shows it (Effekseer does not
             light it), born as the fire dies, rolls out, then greys and thins as it hangs for about 3 seconds.
             Sparks fly out in streaks that slow and fall. Burning fragments arc out under gravity, each trailing
             smoke, and a few embers drift down.
  fire       upright licks of flame rising and tapering, a flickering glow at their foot, dark smoke rising off them
             and drifting, and a few embers carried up
  shockwave  a refraction ring racing out and slowing (the air bending what is behind it), and a faint bright front.
             shockwave_ground: the ring along the ground and a low skirt of dust rolling out and settling.
             shockwave_water: a dark "slick" ring racing out over the sea, white water after it, a low spray dome.
             The game's ring sprite decides which: laid flat on the sea, on the ground, or facing the camera.
  electric   forked arcs flickering a few frames each, a blue-white glow, and sparks thrown off

The layering follows published breakdowns of real-time explosions (Battlefront II, Star Citizen, realtimevfx):
- Smoke and fire are separate layers. The fire is emissive and coloured by its temperature, drawn added over the
  smoke.
- Lighting is baked into the smoke, since a sprite is flat.
- The flash is short. Sparks live half a second or so.

The other families keep the GPU particles. Tracers and sparks are left to them on purpose.

An explosion or shock ring plays once where the game shows one. Fire and electric play again while the game's effect
lasts. Each effect stops making new particles a second after it starts; what it has made lives out its life.

Your own effect file
--------------------
Put an Effekseer effect file (.efkefc, from the Effekseer 1.8 editor) here, named after a family of the game's
effects: effects\<family>.efkefc. It plays wherever the game shows an effect of that family, in place of the one
above or of the GPU particles' own:

  smoke.efkefc      smoke, smoke trails, burning wreck smoke
  fire.efkefc       fire, flames, burning
  explosion.efkefc  explosions and flak bursts
  dust.efkefc       dust and dirt kicked up
  mist.efkefc       mist, steam and vapour
  water.efkefc      water splashes and spray
  spark.efkefc      sparks and hit flashes
  tracer.efkefc     tracer rounds
  glow.efkefc       glows (lights stay the game's own)
  electric.efkefc   electric arcs
  shockwave.efkefc  shockwave rings
  debris.efkefc     debris bursts
  ember.efkefc      embers

Textures, models and materials the effect uses go beside it, as the editor saved them. An effect is scaled by the
size of the game's effect: one authored about 4 units across matches it.

The game needs to be built with Effekseer: build.bat fetches and builds it (vendor\effekseer). Without Effekseer,
or without a file for a family, the GPU particles draw that family. The log names each effect it loaded.
