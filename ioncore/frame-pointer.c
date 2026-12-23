/*
 * ion/ioncore/frame-pointer.c
 *
 * Copyright (c) Tuomo Valkonen 1999-2007.
 *
 * See the included file LICENSE for details.
 */

#include <string.h>

#include <X11/extensions/shape.h>

#include <libtu/objp.h>
#include <libtu/minmax.h>
#include <libmainloop/signal.h>

#include "common.h"
#include "global.h"
#include "pointer.h"
#include "cursor.h"
#include "focus.h"
#include "attach.h"
#include "resize.h"
#include "grab.h"
#include "frame.h"
#include "framep.h"
#include "frame-pointer.h"
#include "frame-draw.h"
#include "bindmaps.h"
#include "infowin.h"
#include "rectangle.h"
#include "xwindow.h"
#include "names.h"
#include "presize.h"
#include "llist.h"


static int p_tab_x=0, p_tab_y=0, p_tabnum=-1;
/* Position of the tab relative to the pointer */
static int p_tab_dx=0, p_tab_dy=0;
static WInfoWin *tabdrag_infowin=NULL;
static WTimer *tabdrag_timer=NULL;

/* Time between the steps when tabs slide aside, in milliseconds. Each step
 * halves the remaining distance.
 */
#define TABDRAG_SLIDE_DELAY 16

/* Width of the outline of the dragged tab */
#define TABDRAG_OUTLINE 1


/*{{{ Frame press */


static WRegion *sub_at_tab(WFrame *frame)
{
    return mplex_mx_nth((WMPlex*)frame, p_tabnum);
}


/* Get the area of the frame where the pointer is considered to be on a tab. */
static void tab_area_geom(WFrame *frame, WRectangle *g)
{
    frame_bar_geom(frame, g);

    /* Borders act like tabs at top of the parent region */
    if(REGION_GEOM(frame).y==0){
        g->h+=g->y;
        g->y=0;
    }
}


int frame_press(WFrame *frame, XButtonEvent *ev, WRegion **reg_ret)
{
    WRegion *sub=NULL;
    WRectangle g;

    p_tabnum=-1;

    window_p_resize_prepare((WWindow*)frame, ev);

    /* Check tab */

    tab_area_geom(frame, &g);

    if(rectangle_contains(&g, ev->x, ev->y)){
        p_tabnum=frame_tab_at_x(frame, ev->x);

        region_rootpos((WRegion*)frame, &p_tab_x, &p_tab_y);
        p_tab_x+=g.x+frame_nth_tab_x(frame, p_tabnum);
        p_tab_y+=g.y;
        p_tab_dx=p_tab_x-ev->x_root;
        p_tab_dy=p_tab_y-ev->y_root;

        sub=mplex_mx_nth(&(frame->mplex), p_tabnum);

        if(reg_ret!=NULL)
            *reg_ret=sub;

        return FRAME_AREA_TAB;
    }else{
        WLListIterTmp tmp;
        FRAME_MX_FOR_ALL(sub, frame, tmp){
            p_tabnum++;
            if(sub==FRAME_CURRENT(frame))
                break;
        }

        if(sub!=NULL){
            p_tab_x=ev->x_root-frame_nth_tab_w(frame, p_tabnum)/2;
            p_tab_y=ev->y_root-frame->bar_h/2;
            p_tab_dx=p_tab_x-ev->x_root;
            p_tab_dy=p_tab_y-ev->y_root;
        }else{
            p_tabnum=-1;
        }
    }


    /* Check border */

    frame_border_inner_geom(frame, &g);

    if(rectangle_contains(&g, ev->x, ev->y))
        return FRAME_AREA_CLIENT;

    return FRAME_AREA_BORDER;
}


/*}}}*/


/*{{{ Tab drag */


static ExtlExportedFn *tabdrag_safe_fns[]={
    (ExtlExportedFn*)&mplex_switch_nth,
    (ExtlExportedFn*)&mplex_switch_next,
    (ExtlExportedFn*)&mplex_switch_prev,
    NULL
};

static ExtlSafelist tabdrag_safelist=EXTL_SAFELIST_INIT(tabdrag_safe_fns);


#define BUTTONS_MASK \
    (Button1Mask|Button2Mask|Button3Mask|Button4Mask|Button5Mask)


static bool tabdrag_kbd_handler(WRegion *reg, XEvent *xev)
{
    XKeyEvent *ev=&xev->xkey;
    WBinding *binding=NULL;

    if(ev->type==KeyRelease)
        return FALSE;

    assert(reg!=NULL);

    binding=bindmap_lookup_binding(ioncore_screen_bindmap, BINDING_KEYPRESS,
                                   ev->state&~BUTTONS_MASK, ev->keycode);

    if(binding!=NULL && binding->func!=extl_fn_none()){
        extl_protect(&tabdrag_safelist);
        extl_call(binding->func, "o", NULL, region_screen_of(reg));
        extl_unprotect(&tabdrag_safelist);
    }

    return FALSE;
}


static void setup_dragwin(WFrame *frame, uint tab)
{
    WRootWin *rw;
    WFitParams fp;
    const char *tab_style=framemode_get_tab_style(frame->mode);

    assert(tabdrag_infowin==NULL);

    rw=region_rootwin_of((WRegion*)frame);

    fp.mode=REGION_FIT_EXACT;
    fp.g.x=p_tab_x;
    fp.g.y=p_tab_y;
    fp.g.w=frame_nth_tab_w(frame, tab);
    fp.g.h=frame->bar_h;

    tabdrag_infowin=create_infowin((WWindow*)rw, &fp, tab_style);

    if(tabdrag_infowin==NULL)
        return;

    frame_setup_dragwin_style(frame, infowin_stylespec(tabdrag_infowin), tab);

    if(frame->titles[tab].text!=NULL){
        char *buf=INFOWIN_BUFFER(tabdrag_infowin);
        strncpy(buf, frame->titles[tab].text, INFOWIN_BUFFER_LEN-1);
        buf[INFOWIN_BUFFER_LEN-1]='\0';
    }

    XSetWindowBorder(ioncore_g.dpy, region_xwindow((WRegion*)tabdrag_infowin),
                     BlackPixel(ioncore_g.dpy, rw->xscr));
    XSetWindowBorderWidth(ioncore_g.dpy,
                          region_xwindow((WRegion*)tabdrag_infowin),
                          TABDRAG_OUTLINE);

#ifdef ShapeInput
    /* Let fnd see what is below the tab. */
    if(ioncore_g.shape_extension){
        XShapeCombineRectangles(ioncore_g.dpy,
                                region_xwindow((WRegion*)tabdrag_infowin),
                                ShapeInput, 0, 0, NULL, 0, ShapeSet,
                                Unsorted);
    }
#endif
}


static WRegion *fnd(Window root, int x, int y)
{
    Window win=root;
    int dstx, dsty;
    WRegion *reg=NULL;
    WWindow *w=NULL;
    WScreen *scr;

    FOR_ALL_SCREENS(scr){
        if(region_root_of((WRegion*)scr)==root &&
           rectangle_contains(&REGION_GEOM(scr), x, y)){
            break;
        }
    }

    w=(WWindow*)scr;

    while(w!=NULL){
        if(HAS_DYN(w, region_handle_drop))
            reg=(WRegion*)w;

        if(!XTranslateCoordinates(ioncore_g.dpy, root, w->win,
                                  x, y, &dstx, &dsty, &win)){
            break;
        }

        w=XWINDOW_REGION_OF_T(win, WWindow);
        /*x=dstx;
        y=dsty;*/
    }

    return reg;
}


/* Space a tab takes on the bar, including the spacing to the next one. */
static int tab_space(WFrame *frame, int i)
{
    GrBorderWidths bdw=GR_BORDER_WIDTHS_INIT;

    if(frame->bar_brush!=NULL)
        grbrush_get_border_widths(frame->bar_brush, &bdw);

    return (frame_nth_tab_w(frame, i)
            +(i==frame->titles_n-1 ? (int)bdw.spacing : 0));
}


/* Is a tab dragged with the pointer at the given root window coordinates to
 * be kept on the tab bar of the frame it is from? As it is easy to slip off
 * the bar when moving along it, the tab only leaves the bar when the pointer
 * is more than the height of the bar away from it.
 */
static bool tabdrag_on_bar(WFrame *frame, Window root, int x, int y)
{
    int fx, fy;
    WRectangle g;
    WRegion *reg;

    if(FRAME_MCOUNT(frame)<2 || frame->bar_h==0 ||
       frame->tab_dragged_idx>=FRAME_MCOUNT(frame) ||
       frame_nth_tab_w(frame, frame->tab_dragged_idx)==0){
        return FALSE;
    }

    region_rootpos((WRegion*)frame, &fx, &fy);
    tab_area_geom(frame, &g);
    g.x+=fx;
    g.y+=fy;

    if(x<fx || x>=fx+REGION_GEOM(frame).w ||
       y<g.y-frame->bar_h || y>=g.y+g.h+frame->bar_h){
        return FALSE;
    }

    reg=fnd(root, x, y);

    if(reg==(WRegion*)frame || (reg!=NULL && OBJ_IS(reg, WScreen)))
        return TRUE;

    /* The pointer is on something else. That is where the tab goes, unless
     * the pointer has just slipped off the top of the bar.
     */
    if(y>=g.y || reg==NULL || !OBJ_IS(reg, WFrame))
        return FALSE;

    region_rootpos(reg, &fx, &fy);
    tab_area_geom((WFrame*)reg, &g);

    return !rectangle_contains(&g, x-fx, y-fy);
}


/* Which index would leave the dragged tab closest to where it is now, with
 * its left edge at x (relative to the frame)?
 */
static int tabdrag_closest_idx(WFrame *frame, int x)
{
    WRectangle g;
    int i, w, idx=0;

    frame_bar_geom(frame, &g);

    for(i=0; i<frame->titles_n; i++){
        if(i==frame->tab_dragged_idx)
            continue;
        w=tab_space(frame, i);
        if(x<g.x+w/2)
            break;
        g.x+=w;
        idx++;
    }

    return idx;
}


/* Move the tabs a step towards where they make room for the dragged tab. */
static void tabdrag_slide(WTimer *timer, Obj *obj)
{
    WFrame *frame=(WFrame*)obj;
    int i, from, to, space, dest, left;
    bool more=FALSE;

    if(frame==NULL || frame->tab_offs==NULL)
        return;

    from=frame->tab_dragged_idx;
    to=(frame->tab_drop_idx>=0 ? frame->tab_drop_idx : from);
    space=tab_space(frame, from);

    for(i=0; i<frame->titles_n; i++){
        dest=(i>from && i<=to
              ? -space
              : (i<from && i>=to ? space : 0));
        left=dest-frame->tab_offs[i];

        if(timer!=NULL && (left<-2 || left>2)){
            left/=2;
            more=TRUE;
        }
        frame->tab_offs[i]+=left;
    }

    frame_draw_bar(frame, TRUE);

    if(more){
        timer_set(timer, TABDRAG_SLIDE_DELAY,
                  (WTimerHandler*)tabdrag_slide, (Obj*)frame);
    }
}


static void tabdrag_set_drop_idx(WFrame *frame, int idx)
{
    if(idx==frame->tab_drop_idx){
        if(idx>=0){
            /* Do not wait for the expose event to draw what the dragged tab
             * no longer covers.
             */
            frame_draw_bar(frame, TRUE);
        }
        return;
    }

    if(frame->tab_offs==NULL){
        frame->tab_offs=ALLOC_N(int, frame->titles_n);
        if(frame->tab_offs==NULL)
            return;
    }

    frame->tab_drop_idx=idx;

    if(tabdrag_timer==NULL)
        tabdrag_timer=create_timer();

    if(tabdrag_timer==NULL || !timer_is_set(tabdrag_timer))
        tabdrag_slide(tabdrag_timer, (Obj*)frame);
    else
        frame_draw_bar(frame, TRUE);
}


/* Update the position of the dragged tab, and show where it would go. */
static void tabdrag_update(WFrame *frame, Window root, int x, int y)
{
    WRectangle g, bg;
    int fx, fy, i, end, idx=-1;

    p_tab_x=x+p_tab_dx;
    p_tab_y=y+p_tab_dy;

    g.x=p_tab_x;
    g.y=p_tab_y;

    if(tabdrag_on_bar(frame, root, x, y)){
        region_rootpos((WRegion*)frame, &fx, &fy);
        frame_bar_geom(frame, &bg);

        end=bg.x;
        for(i=0; i<frame->titles_n; i++){
            if(i!=frame->tab_dragged_idx)
                end+=tab_space(frame, i);
        }

        g.x=fx+MAXOF(bg.x, MINOF(end, g.x-fx));
        g.y=fy+bg.y;

        idx=tabdrag_closest_idx(frame, g.x-fx);
    }

    if(tabdrag_infowin!=NULL){
        g.x-=TABDRAG_OUTLINE;
        g.y-=TABDRAG_OUTLINE;
        g.w=REGION_GEOM(tabdrag_infowin).w;
        g.h=REGION_GEOM(tabdrag_infowin).h;
        region_fit((WRegion*)tabdrag_infowin, &g, REGION_FIT_EXACT);
    }

    tabdrag_set_drop_idx(frame, idx);
}


static void p_tabdrag_motion(WFrame *frame, XMotionEvent *ev,
                             int UNUSED(dx), int UNUSED(dy))
{
    tabdrag_update(frame, ev->root, ev->x_root, ev->y_root);
}


static void p_tabdrag_begin(WFrame *frame, XMotionEvent *ev,
                            int dx, int dy)
{
    if(p_tabnum<0)
        return;

    ioncore_change_grab_cursor(IONCORE_CURSOR_DRAG);

    setup_dragwin(frame, p_tabnum);

    frame->tab_dragged_idx=p_tabnum;
    frame_update_attr_nth(frame, p_tabnum);

    frame_draw_bar(frame, FALSE);

    p_tabdrag_motion(frame, ev, dx, dy);

    if(tabdrag_infowin!=NULL)
        window_map((WWindow*)tabdrag_infowin);
}


static bool drop_ok(WRegion *mgr, WRegion *reg)
{
    WRegion *reg2=mgr;
    for(reg2=mgr; reg2!=NULL; reg2=region_manager(reg2)){
        if(reg2==reg)
            goto err;
    }

    for(reg2=REGION_PARENT_REG(mgr); reg2!=NULL; reg2=REGION_PARENT_REG(reg2)){
        if(reg2==reg)
            goto err;
    }

    return TRUE;

err:
    warn(TR("Attempt to make region %s manage its ancestor %s."),
         region_name(mgr), region_name(reg));
    return FALSE;
}


static void tabdrag_deinit(WFrame *frame)
{
    int idx=frame->tab_dragged_idx;
    frame->tab_dragged_idx=-1;
    frame_reset_tab_offs(frame);
    frame_update_attr_nth(frame, idx);

    if(tabdrag_timer!=NULL){
        destroy_obj((Obj*)tabdrag_timer);
        tabdrag_timer=NULL;
    }

    if(tabdrag_infowin!=NULL){
        destroy_obj((Obj*)tabdrag_infowin);
        tabdrag_infowin=NULL;
    }
}


static void tabdrag_killed(WFrame *frame)
{
    tabdrag_deinit(frame);
    if(!OBJ_IS_BEING_DESTROYED(frame))
        frame_draw_bar(frame, TRUE);
}


static void p_tabdrag_end(WFrame *frame, XButtonEvent *ev)
{
    WRegion *sub=NULL;
    WRegion *dropped_on;
    int idx;

    sub=sub_at_tab(frame);

    tabdrag_update(frame, ev->root, ev->x_root, ev->y_root);
    idx=frame->tab_drop_idx;

    tabdrag_deinit(frame);

    /* Must be same root window */
    if(sub==NULL || ev->root!=region_root_of(sub))
        return;

    if(idx>=0){
        /* On the tab bar of the same frame */
        if(idx!=mplex_get_index(&frame->mplex, sub))
            mplex_set_index(&frame->mplex, sub, idx);
        else
            frame_draw_bar(frame, TRUE);
        return;
    }

    dropped_on=fnd(ev->root, ev->x_root, ev->y_root);

    if(dropped_on==NULL || dropped_on==(WRegion*)frame ||
       dropped_on==sub || !drop_ok(dropped_on, sub)){
        frame_draw_bar(frame, TRUE);
        return;
    }

    if(region_handle_drop(dropped_on, p_tab_x, p_tab_y, sub))
        region_goto(dropped_on);
    else
        frame_draw_bar(frame, TRUE);
}


/*EXTL_DOC
 * Start dragging the tab that the user pressed on with the pointing device.
 * While the tab is on the tab bar of its frame, the other tabs move aside to
 * show the position it gets when dropped there. When moved away from the bar,
 * it can be dropped on another frame.
 * This function should only be used by binding it to \emph{mpress} or
 * \emph{mdrag} action with area ''tab''.
 */
EXTL_EXPORT_MEMBER
void frame_p_tabdrag(WFrame *frame)
{
    if(p_tabnum<0)
        return;

    ioncore_set_drag_handlers((WRegion*)frame,
                        (WMotionHandler*)p_tabdrag_begin,
                        (WMotionHandler*)p_tabdrag_motion,
                        (WButtonHandler*)p_tabdrag_end,
                        tabdrag_kbd_handler,
                        (GrabKilledHandler*)tabdrag_killed);
}


/*}}}*/


/*{{{ switch_tab */


/*EXTL_DOC
 * Display the region corresponding to the tab that the user pressed on.
 * This function should only be used by binding it to a mouse action.
 */
EXTL_EXPORT_MEMBER
void frame_p_switch_tab(WFrame *frame)
{
    WRegion *sub;

    if(ioncore_pointer_grab_region()!=(WRegion*)frame)
        return;

    sub=sub_at_tab(frame);

    if(sub!=NULL){
        bool mcf=region_may_control_focus((WRegion*)frame);
        region_goto_flags(sub, (mcf
                                ? REGION_GOTO_FOCUS|REGION_GOTO_NOWARP
                                : 0));
    }
}


/*}}}*/

