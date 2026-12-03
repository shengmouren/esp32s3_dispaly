// LCDwiki ES3C35P / ES3C35P-NS. Units: mm.
// F6 and export STL, or use the command line with -D 'part="front"'.
part = "assembly"; // [assembly,front,rear,buttons]
board_length = 101.50;
board_width = 54.50;
edge_clearance = 0.65; // Per side, XY only. Hole and port datums stay fixed.
wall = 2.20;
floor_thickness = 2.40;
rear_extension = 20.00; // Extra depth behind the original back plane.
pcb_back = 8.00;       // PCB rear in the original board coordinate system.
pcb_thickness = 1.60;
display_stack = 4.20; // Maximum from the board front per dimensioned drawing.
glass_gap = 0.60;
face_thickness = 1.80;
nut_flats = 5.30;     // M2.5 hex nut clearance across flats.
nut_depth = 2.35;
screw_hole = 2.90;    // M2.5 clearance hole in printed parts.

$fn = 64;
eps = 0.02;
back_z = -rear_extension;
pcb_front = pcb_back + pcb_thickness;
roof = pcb_front + display_stack + glass_gap;
height = roof + face_thickness;
seam = pcb_front;
rim = edge_clearance + wall;
// Landscape, screen facing viewer and USB on left: X grows from USB to antenna;
// Y grows from TF/speaker edge to the expansion headers. Z grows toward glass.
mounts = [for (x=[3.50,board_length-3.50], y=[3.30,board_width-3.30]) [x,y]];
button_centers = [13.52,40.95]; // RESET, BOOT on the USB end.
guide_top = 3.55;
button_inset = 0.20;
flange = 1.40;
rod_length = guide_top - (back_z + button_inset);

module rounded_rect(x0,y0,x1,y1,r) {
    hull() for (x=[x0+r,x1-r], y=[y0+r,y1-r]) translate([x,y]) circle(r=r);
}
module profile(gap) {
    rounded_rect(-gap,-gap,board_length+gap,board_width+gap,3.5+gap);
}
module outline(z0,z1) {
    bevel = 0.65;
    bottom = z0==back_z ? bevel : 0;
    top = z1==height ? bevel : 0;
    hull() {
        translate([0,0,z0]) linear_extrude(eps) profile(rim-bottom);
        translate([0,0,z0+bottom]) linear_extrude(z1-z0-bottom-top) profile(rim);
        translate([0,0,z1-eps]) linear_extrude(eps) profile(rim-top);
    }
}
module cavity(z0,z1) {
    translate([0,0,z0]) linear_extrude(z1-z0) profile(edge_clearance);
}
module posts(z0,z1,r) {
    for (xy=mounts) translate([xy.x,xy.y,z0]) cylinder(h=z1-z0,r=r);
}
module window(grow) {
    // AA at X 16.66..90.10 and Y 2.77..51.73. Offset is intentional.
    rounded_rect(15.60-grow,1.72-grow,91.16+grow,52.78+grow,1.2+grow);
}
module display_cut() {
    translate([0,0,roof-eps]) linear_extrude(face_thickness+2*eps) window(0);
    hull() {
        translate([0,0,height-0.85]) linear_extrude(eps) window(0);
        translate([0,0,height]) linear_extrude(eps) window(0.85);
    }
}
module front() {
    difference() {
        union() {
            difference() {
                outline(seam,height);
                cavity(seam-eps,roof);
            }
            // End pads seat only on the PCB mounting lands, outside the glass.
            posts(pcb_front,roof+eps,3.05);
            // Keep the microphone airway separate from the large interior volume.
            translate([97.56,9.82,pcb_front+0.45])
                cylinder(h=roof-pcb_front-0.45+eps,r=2.8);
        }
        display_cut();
        // Upper half of the cable relief crosses the seam for thicker USB plugs.
        block(-rim-1,19.55,seam-eps,1.4,34.95,pcb_back+3.35);
        posts(pcb_front-eps,height+eps,screw_hole/2);
        translate([97.56,9.82,pcb_front]) cylinder(h=height-pcb_front+eps,d=3.6);
    }
}
module block(x0,y0,z0,x1,y1,z1) {
    translate([x0,y0,z0]) cube([x1-x0,y1-y0,z1-z0]);
}
module rear_slot(x,y,length,width) {
    translate([x,y,back_z-eps]) linear_extrude(floor_thickness+2*eps)
        hull() for (dx=[-(length-width)/2,(length-width)/2])
            translate([dx,0]) circle(d=width);
}
module grille() {
    // Ring counts scale with circumference for uniform webs between holes.
    translate([board_length/2,board_width/2,back_z-eps])
        for (ring=[0:4]) {
            count = max(1,6*ring);
            for (i=[0:count-1]) rotate([0,0,360*(i + (ring%2)/2)/count])
                translate([3.4*ring,0,0]) cylinder(h=floor_thickness+2*eps,d=2.5,$fn=24);
        }
    for (side=[-1,1], row=[-2:2])
        rear_slot(board_length/2 + side*25.5,board_width/2 + row*4,
                  13-abs(row)*2,1.9);
}
module screw_tower(x,y) {
    // A wide tower supports the plate via a narrower pad on the PCB land.
    translate([x,y,back_z+floor_thickness-eps])
        cylinder(h=pcb_back-2-(back_z+floor_thickness-eps),r=4.5);
    translate([x,y,pcb_back-2-eps]) cylinder(h=1.5+eps,r1=4.5,r2=3.15);
    translate([x,y,pcb_back-0.5-eps]) cylinder(h=0.5+eps,r=3.15);
}
module nut_channel(x,y) {
    // Feed each nut sideways from inside the empty tray before adding the PCB.
    hull() for (offset=[0, y<board_width/2 ? 6 : -6])
        translate([x,y+offset,0]) rotate([0,0,30])
            cylinder(h=nut_depth,r=nut_flats/sqrt(3),$fn=6);
}
module pusher() {
    // Print flange down. In assembly the flange faces the tactile switch.
    cylinder(h=flange,d=6.6);
    translate([0,0,flange-eps]) cylinder(h=rod_length+eps,d=4.6);
}
module rear() {
    difference() {
        union() {
            difference() {
                outline(back_z,seam);
                cavity(back_z+floor_thickness,seam+eps);
            }
            for (xy=mounts) screw_tower(xy.x,xy.y);
            for (y=button_centers)
                translate([3.26,y,back_z+floor_thickness-eps])
                    cylinder(h=guide_top-(back_z+floor_thickness-eps),d=7.5);
        }
        posts(-2,pcb_back+eps,screw_hole/2);
        for (xy=mounts) nut_channel(xy.x,xy.y);
        // USB cable overmould and a low sill below the connector.
        block(-rim-1,19.55,1.80,1.4,34.95,seam+eps);
        // A side notch at card height preserves access without opening the back.
        block(60.6,-rim-1,0,80,6.8,seam+eps);
        for (y=button_centers)
            translate([3.26,y,back_z-eps]) cylinder(h=guide_top-back_z+2*eps,d=5.3);
        grille();
    }
}

// Both STL modes place the broad exterior face directly on the bed.
if (part=="front") translate([0,board_width,height]) rotate([180,0,0]) front();
else if (part=="rear") translate([0,0,-back_z]) rear();
else if (part=="buttons") for (x=[0,12]) translate([x,0,0]) pusher();
else {
    color([0.18,0.31,0.35]) rear();
    color([0.30,0.48,0.51]) front();
    for (y=button_centers) color([0.53,0.68,0.69])
        translate([3.26,y,guide_top+flange]) rotate([180,0,0]) pusher();
}
