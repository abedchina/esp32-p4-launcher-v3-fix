# Zone Guard, step 1: a photo of the place to guard, while it is EMPTY.
# Point the camera at it (a stove, a socket, a drawer) and do not move the camera afterwards.
import p4

print(p4.camera.save("photo1"))      # -> /sd/zones/photo1.jpg on the card
print("photos:", p4.camera.photos())
