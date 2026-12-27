/* What the remote and the setup page have in common. Pulled in by embed.py. */
"use strict";
var $=function(s){return document.querySelector(s)};
var still=matchMedia("(prefers-reduced-motion: reduce)").matches;

/* Stretch each line of display type to its box: short names come out wide, long
   ones condensed, exactly like on the device. Measured on the ink, not on the
   letters' side bearings, so both edges line up. */
var ruler=document.createElement("canvas").getContext("2d");
function fit(box){
  var span=box.firstElementChild,text=span.textContent.toUpperCase();
  var h=box.clientHeight,w=box.clientWidth,size=h/.711;      /* a capital is .711 em */
  if(!text||!w)return;
  ruler.font="900 100px Globo";
  var m=ruler.measureText(text),l=-m.actualBoundingBoxLeft,ink=m.actualBoundingBoxRight-l;
  if(!(ink>0))return;
  var sx=w/(ink*size/100);
  span.style.fontSize=size+"px";
  span.style.transform="translateX("+(-l*size/100*sx)+"px) scaleX("+sx+")";
  span.style.visibility="visible";
}
function fitAll(){Array.prototype.forEach.call(document.querySelectorAll(".display"),fit)}
addEventListener("resize",fitAll);
document.fonts&&document.fonts.load("900 20px Globo").then(fitAll);

/* The globe of the boot screen, in miniature: tilted like the earth, once around
   in 5.5 seconds. It stands still when nothing plays and hurries while tuning. */
var globe={speed:1};
(function(){
  var cv=$("#globe"),c=cv.getContext("2d"),R=Math.min(3,devicePixelRatio||1),S=24*R;
  cv.width=cv.height=S;
  var cT=Math.cos(.349),sT=Math.sin(.349),turn=1.2,pace=1,last=0;
  function line(n,at){
    var pen=false;c.beginPath();
    for(var i=0;i<=n;i++){
      var p=at(i/n),x=Math.cos(p[0])*Math.sin(p[1]),y=Math.sin(p[0]),z=Math.cos(p[0])*Math.cos(p[1]);
      if(y*sT+z*cT<=0){pen=false;continue}
      c[pen?"lineTo":"moveTo"](S/2+r*x,S/2-r*(y*cT-z*sT));pen=true;
    }
    c.stroke();
  }
  var r=S/2-1.2*R;
  function draw(now){
    var dt=Math.min(100,now-last);last=now;
    pace+=(globe.speed-pace)*Math.min(1,dt/400);
    turn+=dt*.00114*pace;
    c.clearRect(0,0,S,S);
    c.strokeStyle=getComputedStyle(cv).color;c.lineCap="round";
    c.globalAlpha=1;c.lineWidth=1.3*R;c.beginPath();c.arc(S/2,S/2,r,0,7);c.stroke();
    c.globalAlpha=.75;c.lineWidth=R;
    for(var m=0;m<8;m++)line(20,function(t){return[(t-.5)*3.08,turn+m*Math.PI/4]});
    for(var p=-1;p<2;p++)line(36,function(t){return[p*Math.PI/4,t*6.2832]});
  }
  if(still)draw(0);
  else(function tick(now){if(now-last>30)draw(now);requestAnimationFrame(tick)})(performance.now());
})();
