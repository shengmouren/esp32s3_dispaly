// LCDwiki ES3C35P / ES3C35P-NS. Units: mm.
// F6 and export STL, or use the command line with -D 'part="front"'.
part = "assembly"; // [assembly,front,rear]
board_length = 101.50;
board_width = 54.50;
edge_clearance = 0.65; // Per side, XY only. Hole and port datums stay fixed.
wall = 2.20;
floor_thickness = 2.40;
pcb_back = 8.00;      // From the outside face of the back to the PCB rear.
pcb_thickness = 1.60;
display_stack = 4.20; // Maximum from the board front per dimensioned drawing.
glass_gap = 0.60;
face_thickness = 1.80;
nut_flats = 5.30;     // M2.5 hex nut clearance across flats.
nut_depth = 2.35;
screw_hole = 2.90;    // M2.5 clearance hole in printed parts.

$fn = 64;
eps = 0.02;
pcb_front = pcb_back + pcb_thickness;
roof = pcb_front + display_stack + glass_gap;
height = roof + face_thickness;
seam = pcb_front;
rim = edge_clearance + wall;
// Landscape, screen facing viewer and USB on left: X grows from USB to antenna;
// Y grows from TF/speaker edge to the expansion headers. Z grows toward glass.
mounts = [for (x=[3.50,board_length-3.50], y=[3.30,board_width-3.30]) [x,y]];

module rounded_rect(x0,y0,x1,y1,r) {
    hull() for (x=[x0+r,x1-r], y=[y0+r,y1-r]) translate([x,y]) circle(r=r);
}
module profile(gap) {
    rounded_rect(-gap,-gap,board_length+gap,board_width+gap,3.5+gap);
}
module outline(z0,z1) {
    bevel = 0.65;
    bottom = z0==0 ? bevel : 0;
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
    translate([x,y,-eps]) linear_extrude(floor_thickness+2*eps)
        hull() for (dx=[-(length-width)/2,(length-width)/2])
            translate([dx,0]) circle(d=width);
}
module rear() {
    difference() {
        union() {
            difference() {
                outline(0,seam);
                cavity(floor_thickness,seam+eps);
            }
            posts(floor_thickness-eps,pcb_back,3.15);
        }
        posts(-eps,pcb_back+eps,screw_hole/2);
        // Open rear pockets allow replacing ordinary M2.5 hex nuts.
        for (xy=mounts)
            translate([xy.x,xy.y,-eps]) rotate([0,0,30])
                cylinder(h=nut_depth+eps,r=nut_flats/sqrt(3),$fn=6);
        // USB cable overmould and a low sill below the connector.
        block(-rim-1,19.55,1.80,1.4,34.95,seam+eps);
        // Open to the back for fingernail access to the recessed microSD.
        block(60.6,-rim-1,-eps,80.0,6.8,seam+eps);
        // Speaker + BAT: edge and rear access for the cable and plug.
        block(21.5,-rim-1,-eps,32.7,6.6,seam+eps);
        block(35.9,45.7,-eps,47.4,board_width+rim+1,seam+eps);
        // IIC, UART and free GPIO headers on the expansion edge.
        for (x=[17.74,64.04,83.74])
            block(x-5.7,48.1,-eps,x+5.7,board_width+rim+1,seam+eps);
        // Rear-facing RESET/BOOT and RGB indicator apertures.
        for (y=[13.52,40.95])
            translate([3.26,y,-eps]) cylinder(h=floor_thickness+2*eps,d=6.6);
        translate([54.06,49.26,-eps]) cylinder(h=floor_thickness+2*eps,d=5.4);
        for (y=[16:4:36]) rear_slot(42,y,17,1.8);
    }
}

// Both STL modes place the broad exterior face directly on the bed.
if (part=="front") translate([0,board_width,height]) rotate([180,0,0]) front();
else if (part=="rear") rear();
else {
    color([0.18,0.31,0.35]) rear();
    color([0.30,0.48,0.51]) front();
}
