/*
===========================================================================
Copyright (C) 2013 - 2026, OpenJK contributors

This file is part of the OpenJK source code.

OpenJK is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License version 2 as
published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/

// g_playerbot.cpp -- AI mode: the game plays the player's character
//
// Toggled with the "playerbot" command, state kept in the cvar g_playerBot.
//
// The bot only replaces the player's usercmd, everything after that (movement, weapons,
// triggers, saving) runs as if a person had pressed the keys. Saber fights are left to
// the NPC Jedi AI. That code needs an ent->NPC, so the player borrows one from this file
// while a decision is made and never has it outside of G_PlayerBotThink.
//
// Outside of fights it walks the level's NPC navigation graph to things that make the
// level go on: triggers that haven't fired, buttons, needed items, unvisited places. Where
// the graph ends it looks for ways to walk, crawl or jump on with the player's own abilities.

#include "b_local.h"
#include "g_functions.h"
#include "g_nav.h"
#include "g_navigator.h"
#include "wp_saber.h"
#include "../cgame/cg_local.h"
#include <algorithm>
#include <vector>

extern void		SetNPCGlobals( gentity_t *ent );
extern void		SaveNPCGlobals();
extern void		RestoreNPCGlobals();
extern void		NPC_BSJedi_Default( void );
extern qboolean	G_ValidEnemy( gentity_t *self, gentity_t *enemy );
extern qboolean	G_EntIsBreakable( int entityNum, gentity_t *breaker );
extern qboolean	ValidUseTarget( gentity_t *ent );
extern Vehicle_t *G_IsRidingVehicle( gentity_t *ent );
extern void		ForceHeal( gentity_t *self );
extern qboolean	WP_ForcePowerUsable( gentity_t *self, forcePowers_t forcePower, int overrideAmt );
extern void		ItemUse_Bacta( gentity_t *ent );

extern cvar_t	*g_playerBot;
extern cvar_t	*g_speed;
extern cvar_t	*g_gravity;
extern cvar_t	*g_developer;
extern qboolean	player_locked;

#define	BOT_MAX_NODES			2048
#define	BOT_DECISION_MSEC		50		// the step NPC turn speeds are made for
#define	BOT_ENEMY_RANGE			1500.0f
#define	BOT_ENEMY_MEMORY		6000	// keep hunting an enemy this long after losing sight
#define	BOT_ENEMY_GIVE_UP		15000	// leave an enemy alone if it takes no damage for this long
#define	BOT_GOAL_TIMEOUT		45000
#define	BOT_BAN_TIME			60000	// before trying a failed goal again
#define	BOT_DIRECT_RANGE		700.0f	// how far to go without navigation data
#define	BOT_STUCK_DIST			24.0f
#define	BOT_PACING_DIST			100.0f
#define	BOT_TRAIL				16
#define	BOT_MAX_DROP			350.0f	// deeper falls hurt
#define	BOT_JUMP_TESTS			100		// per search, each one is three traces
#define	BOT_JUMP_STARTS			4		// how many places to try for a jump to the same one
#define	BOT_STEP_AHEAD			72.0f	// how far to look for drops when walking
#define	BOT_LEAP_AHEAD			288.0f	// and around us for the leaps of saber fights
#define	BOT_SHOT_SPEED			2000.0f	// about what the guns' shots have

typedef enum
{
	GOAL_NONE,
	GOAL_ITEM,
	GOAL_TRIGGER,
	GOAL_USE,
	GOAL_FORCE,
	GOAL_BREAK,
	GOAL_EXPLORE,
	GOAL_CROSS
} botGoalType_t;

typedef struct botGoal_s
{
	botGoalType_t		type;
	int					id;			// entity number, or node handle for GOAL_EXPLORE and GOAL_CROSS (0 if not to a node)
	vec3_t				spot;		// where to stand
	NAV::TNodeHandle	node;		// WAYPOINT_NONE: walk there directly
	int					startTime;
	int					arriveTime;	// 0 until there
	vec3_t				jumpDest;	// GOAL_CROSS: from spot to here,
	float				jumpApex;	// going up this far, 0: on foot
	qboolean			crouch;		// crawling there
} botGoal_t;

static struct
{
	qboolean	active;
	gNPC_t		npc;

	usercmd_t	cmd;				// the last decision, repeated until the next one
	int			decisionTime;
	int			lastCmdTime;
	int			turnStart;			// turning from viewFrom to viewTo, in usercmd time
	vec3_t		viewFrom;
	vec3_t		viewTo;

	botGoal_t	goal;
	int			nextGoalTime;
	int			movedTime;			// last time there was a way to the goal
	int			jumpsTested;		// where to go on with the search for a jump

	int			enemySeenTime;
	int			enemyHurtTime;
	int			enemyHealth;

	vec3_t		stuckOrigin;
	int			stuckTime;
	vec3_t		pacingOrigin;		// the same for walking around in one place
	int			pacingTime;
	vec3_t		crossOrigin;
	int			crossTries;			// jumps along the path near crossOrigin
	vec3_t		trail[BOT_TRAIL];	// where it went without navigation data
	int			trailPos;
	vec3_t		safeOrigin;			// last place on the ground
	int			leapCheckTime;
	int			strafeTime;
	int			strafeDir;
} bot;

// what the bot knows about the level, also collected while the player is in control
static struct
{
	bool		visited[BOT_MAX_NODES];
	int			nodeBan[BOT_MAX_NODES];
	int			entBan[MAX_GENTITIES];
	int			used[MAX_GENTITIES];
	int			nextVisitCheck;
	float		costs[BOT_MAX_NODES];	// from the last goal search
	int			numNodes;
} botMap;

/*
==============
G_PlayerBotInit

New level or loaded game
==============
*/
void G_PlayerBotInit( void )
{
	memset( &bot, 0, sizeof( bot ) );
	memset( &botMap, 0, sizeof( botMap ) );
}

/*
==============
Bot_Start
==============
*/
static void Bot_Start( gentity_t *self, usercmd_t *cmd )
{
	memset( &bot, 0, sizeof( bot ) );
	bot.active = qtrue;
	bot.lastCmdTime = cmd->serverTime;
	VectorCopy( self->currentOrigin, bot.safeOrigin );
	VectorCopy( self->client->ps.viewangles, bot.viewFrom );
	VectorCopy( self->client->ps.viewangles, bot.viewTo );

	gNPC_t *npc = &bot.npc;
	npc->stats.aggression = 5;
	npc->stats.aim = 5;
	npc->stats.earshot = 1024;
	npc->stats.evasion = 5;
	npc->stats.hfov = 180;
	npc->stats.intelligence = 5;
	npc->stats.move = 5;
	npc->stats.reactions = 5;
	npc->stats.vfov = 90;
	npc->stats.vigilance = 1.0f;
	npc->stats.visrange = BOT_ENEMY_RANGE;
	npc->stats.runSpeed = g_speed->integer;
	npc->stats.walkSpeed = g_speed->integer / 3;
	npc->rank = RANK_LT_COMM;
	npc->behaviorState = npc->defaultBehavior = npc->tempBehavior = BS_DEFAULT;
	npc->scriptFlags = SCF_CHASE_ENEMIES|SCF_LOOK_FOR_ENEMIES|SCF_NO_ALERT_TALK;
	npc->aiFlags = NPCAI_NAV_THROUGH_BREAKABLES;
	npc->combatPoint = npc->lastFailedCombatPoint = -1;
	npc->desiredYaw = npc->lastPathAngles[YAW] = self->client->ps.viewangles[YAW];
}

/*
==============
Bot_CanControl

Everything the level or the player has taken over stays with the player: cutscenes, vehicles,
emplaced guns, views through other entities, scopes, being dead
==============
*/
static qboolean Bot_CanControl( gentity_t *self )
{
	playerState_t *ps = &self->client->ps;

	return (qboolean)( !in_camera
		&& !player_locked
		&& self->health > 0
		&& ps->pm_type == PM_NORMAL
		&& ( ps->viewEntity <= 0 || ps->viewEntity >= ENTITYNUM_WORLD )
		&& !( self->s.eFlags & (EF_LOCKED_TO_WEAPON|EF_IN_ATST) )
		&& !G_IsRidingVehicle( self )
		&& cg.zoomMode == 0 );
}

/*
==============
G_PlayerBotState

For the HUD
==============
*/
playerBotState_t G_PlayerBotState( void )
{
	if ( !g_playerBot->integer || !player || !player->client )
	{
		return PLAYERBOT_OFF;
	}
	return Bot_CanControl( player ) ? PLAYERBOT_ON : PLAYERBOT_WAITING;
}

/*
==============
Cmd_PlayerBot_f
==============
*/
void Cmd_PlayerBot_f( gentity_t *ent )
{
	const char	*arg = gi.argc() > 1 ? gi.argv( 1 ) : "";
	qboolean	on = (qboolean)!g_playerBot->integer;

	if ( !Q_stricmp( arg, "on" ) || !Q_stricmp( arg, "1" ) )
	{
		on = qtrue;
	}
	else if ( !Q_stricmp( arg, "off" ) || !Q_stricmp( arg, "0" ) )
	{
		on = qfalse;
	}
	gi.cvar_set( "g_playerBot", on ? "1" : "0" );
	gi.SendServerCommand( ent-g_entities, va( "print \"AI mode %s\n\"", on ? "on" : "off" ) );
}

//===========================================================================
// safety
//===========================================================================

/*
==============
Bot_SafeGround

Is there ground below this point that doesn't hurt?
==============
*/
static qboolean Bot_SafeGround( gentity_t *self, const vec3_t pos )
{
	trace_t	tr;
	vec3_t	down;

	VectorCopy( pos, down );
	down[2] += self->mins[2] - BOT_MAX_DROP;
	gi.trace( &tr, pos, vec3_origin, vec3_origin, down, self->s.number, MASK_PLAYERSOLID|CONTENTS_LAVA|CONTENTS_SLIME, (EG2_Collision)0, 0 );
	if ( tr.fraction == 1.0f || ( tr.contents & (CONTENTS_LAVA|CONTENTS_SLIME) ) )
	{
		return qfalse;
	}
	VectorCopy( tr.endpos, down );
	gi.trace( &tr, pos, vec3_origin, vec3_origin, down, self->s.number, CONTENTS_TRIGGER, (EG2_Collision)0, 0 );
	return (qboolean)( tr.entityNum >= ENTITYNUM_WORLD
		|| ( g_entities[tr.entityNum].svFlags & SVF_INACTIVE )
		|| Q_stricmp( "trigger_hurt", g_entities[tr.entityNum].classname ) );
}

/*
==============
Bot_SafeDir

Can we go this far this way?
==============
*/
static qboolean Bot_SafeDir( gentity_t *self, const vec3_t dir, float range )
{
	const float	step = Q_max( 24.0f, range / 6.0f );

	for ( float dist = step; dist <= range; dist += step )
	{
		vec3_t	ahead;
		trace_t	tr;

		VectorMA( self->currentOrigin, dist, dir, ahead );
		gi.trace( &tr, self->currentOrigin, vec3_origin, vec3_origin, ahead, self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
		if ( tr.fraction < 1.0f )
		{//a wall before the ground ends
			return qtrue;
		}
		if ( !Bot_SafeGround( self, ahead ) )
		{
			return qfalse;
		}
	}
	return qtrue;
}

/*
==============
Bot_RoomToLeap

The leaps, rolls and jump attacks of saber fights can't be stopped halfway, so there may
be no drops anywhere near
==============
*/
static qboolean Bot_RoomToLeap( gentity_t *self )
{
	for ( float yaw = 0.0f; yaw < 360.0f; yaw += 45.0f )
	{
		const vec3_t	angles = { 0, yaw, 0 };
		vec3_t			dir;

		AngleVectors( angles, dir, NULL, NULL );
		if ( !Bot_SafeDir( self, dir, BOT_LEAP_AHEAD ) )
		{
			return qfalse;
		}
	}
	return qtrue;
}

/*
==============
Bot_KeepOffLedges

NPCs are kept from falling down by clip brushes, the player isn't. Turns the keys in
ucmd away from drops, or brakes.
==============
*/
static void Bot_KeepOffLedges( float yaw )
{
	static const float	turns[] = { 45.0f, -45.0f, 90.0f, -90.0f };
	const vec3_t		angles = { 0, yaw, 0 };
	const bool			grounded = NPC->client->ps.groundEntityNum != ENTITYNUM_NONE;
	vec3_t				forward, right, wish, moving;
	float				keys;

	if ( NPC->waterlevel >= 2 )
	{//swimming
		return;
	}
	AngleVectors( angles, forward, right, NULL );
	VectorCopy( NPC->client->ps.velocity, moving );
	moving[2] = 0;
	const float	speed = VectorNormalize( moving );

	if ( !grounded )
	{
		vec3_t	landing;
		VectorMA( NPC->currentOrigin, speed * 0.3f, moving, landing );
		if ( Bot_SafeGround( NPC, landing ) )
		{
			return;
		}
		//back to where there was ground
		VectorSubtract( bot.safeOrigin, NPC->currentOrigin, wish );
		wish[2] = 0;
		VectorNormalize( wish );
		keys = 127.0f;
	}
	else
	{
		VectorCopy( NPC->currentOrigin, bot.safeOrigin );
		if ( speed > 50.0f && !Bot_SafeDir( NPC, moving, BOT_STEP_AHEAD ) )
		{//brake
			VectorScale( moving, -1.0f, wish );
			keys = 127.0f;
		}
		else
		{
			VectorScale( forward, ucmd.forwardmove, wish );
			VectorMA( wish, ucmd.rightmove, right, wish );
			keys = VectorNormalize( wish );
			if ( keys <= 0.0f || Bot_SafeDir( NPC, wish, BOT_STEP_AHEAD ) )
			{
				return;
			}
			const float	wishYaw = vectoyaw( wish );
			bool		found = false;
			for ( size_t i = 0; i < ARRAY_LEN( turns ) && !found; i++ )
			{
				const vec3_t turned = { 0, wishYaw + turns[i], 0 };
				AngleVectors( turned, wish, NULL, NULL );
				found = Bot_SafeDir( NPC, wish, BOT_STEP_AHEAD ) != qfalse;
			}
			if ( !found )
			{
				keys = 0.0f;
			}
		}
	}
	ucmd.forwardmove = (signed char)( DotProduct( wish, forward ) * keys );
	ucmd.rightmove = (signed char)( DotProduct( wish, right ) * keys );
	ucmd.upmove = Q_min( ucmd.upmove, 0 );
}

//===========================================================================
// goals
//===========================================================================

/*
==============
Bot_MarkVisited
==============
*/
static void Bot_MarkVisited( gentity_t *self )
{
	if ( level.time < botMap.nextVisitCheck )
	{
		return;
	}
	botMap.nextVisitCheck = level.time + 200;

	//by position, the other way changes what NPCs use to find the player
	NAV::TNodeHandle node = NAV::GetNearestNode( self->currentOrigin );
	if ( node > 0 && node < BOT_MAX_NODES
		&& Distance( NAV::GetNodePosition( node ), self->currentOrigin ) < 200.0f )
	{
		botMap.visited[node] = true;
	}
}

/*
==============
Bot_NodeCost
==============
*/
static float Bot_NodeCost( NAV::TNodeHandle node )
{
	if ( node < 0 )
	{//on an edge, only its end points have costs
		node = NAV::EdgeStart( node );
	}
	return ( node > 0 && node < botMap.numNodes ) ? botMap.costs[node] : NAV::COST_NO_WAY;
}

/*
==============
Bot_SpotCost

Finds the way to a spot. Fills node and returns the travel cost, -1 if there's no way.
==============
*/
static float Bot_SpotCost( gentity_t *self, const vec3_t spot, NAV::TNodeHandle *node )
{
	vec3_t	pos;

	VectorCopy( spot, pos );
	*node = NAV::GetNearestNode( pos );
	float cost = Bot_NodeCost( *node );
	if ( cost >= 0.0f )
	{
		return cost + NAV::EstimateCostToGoal( pos, *node );
	}

	//not on the graph, but maybe right in front of us
	float dist = Distance( self->currentOrigin, pos );
	*node = WAYPOINT_NONE;
	if ( dist < BOT_DIRECT_RANGE && G_ClearLOS( self, self->client->renderInfo.eyePoint, pos ) )
	{
		return 1000.0f + dist * 2.0f;
	}
	return -1.0f;
}

/*
==============
Bot_DropToFloor
==============
*/
static qboolean Bot_DropToFloor( gentity_t *self, vec3_t pos, float depth )
{
	trace_t	tr;
	vec3_t	down;

	VectorCopy( pos, down );
	down[2] -= depth;
	gi.trace( &tr, pos, vec3_origin, vec3_origin, down, self->s.number, MASK_PLAYERSOLID & ~CONTENTS_BODY, (EG2_Collision)0, 0 );
	if ( tr.startsolid || tr.fraction == 1.0f )
	{
		return qfalse;
	}
	pos[2] = tr.endpos[2] - self->mins[2] + 1.0f;
	return qtrue;
}

/*
==============
Bot_TriggerCost
==============
*/
static float Bot_TriggerCost( gentity_t *self, gentity_t *ent, vec3_t spot, NAV::TNodeHandle *node )
{
	float	best = -1.0f;

	//big triggers: any point of the graph inside will do
	for ( int i = 1; i < botMap.numNodes; i++ )
	{
		if ( botMap.costs[i] < 0.0f || ( best >= 0.0f && botMap.costs[i] >= best ) )
		{
			continue;
		}
		const vec3_t &pos = NAV::GetNodePosition( i );
		if ( pos[0] > ent->absmin[0] && pos[0] < ent->absmax[0]
			&& pos[1] > ent->absmin[1] && pos[1] < ent->absmax[1]
			&& pos[2] + self->maxs[2] - self->mins[2] > ent->absmin[2] && pos[2] < ent->absmax[2] )
		{
			best = botMap.costs[i];
			*node = i;
			VectorCopy( pos, spot );
		}
	}
	if ( best >= 0.0f )
	{
		return best;
	}

	VectorAdd( ent->absmin, ent->absmax, spot );
	VectorScale( spot, 0.5f, spot );
	if ( !Bot_DropToFloor( self, spot, 256.0f ) || spot[2] + self->mins[2] > ent->absmax[2] )
	{
		return -1.0f;
	}
	return Bot_SpotCost( self, spot, node );
}

/*
==============
Bot_UseCost

A place in front of the thing, this far away, from which it can be used
==============
*/
static float Bot_UseCost( gentity_t *self, gentity_t *ent, float away, vec3_t spot, NAV::TNodeHandle *node )
{
	float	best = -1.0f;
	vec3_t	center;

	VectorAdd( ent->absmin, ent->absmax, center );
	VectorScale( center, 0.5f, center );

	for ( int side = 0; side < 4; side++ )
	{
		const int			axis = side >> 1;
		const float			dist = ( ent->absmax[axis] - ent->absmin[axis] ) * 0.5f + self->maxs[0] + away;
		vec3_t				pos;
		NAV::TNodeHandle	posNode;
		trace_t				tr;

		VectorCopy( center, pos );
		pos[axis] += ( side & 1 ) ? dist : -dist;

		gi.trace( &tr, pos, vec3_origin, vec3_origin, center, self->s.number, MASK_SOLID, (EG2_Collision)0, 0 );
		if ( tr.startsolid || ( tr.fraction < 1.0f && tr.entityNum != ent->s.number ) || !Bot_DropToFloor( self, pos, 256.0f ) )
		{
			continue;
		}
		if ( ent->absmin[2] - pos[2] > 40.0f + away || pos[2] - ent->absmax[2] > away )
		{//out of reach
			continue;
		}
		const float cost = Bot_SpotCost( self, pos, &posNode );
		if ( cost >= 0.0f && ( best < 0.0f || cost < best ) )
		{
			best = cost;
			*node = posNode;
			VectorCopy( pos, spot );
		}
	}
	return best;
}

/*
==============
Bot_WantsTrigger
==============
*/
static qboolean Bot_WantsTrigger( gentity_t *self, gentity_t *ent )
{
	if ( ent->e_TouchFunc != touchF_Touch_Multi
		|| ( ent->svFlags & SVF_INACTIVE )
		|| ent->aimDebounceTime )		//the player has set it off before
	{
		return qfalse;
	}
	if ( !ent->target && !ent->target2 && !ent->target3 && !ent->target4 && !ent->behaviorSet[BSET_USE] )
	{//only switches ambient sounds
		return qfalse;
	}
	if ( ent->noDamageTeam && ent->noDamageTeam != self->client->playerTeam )
	{
		return qfalse;
	}
	if ( !( ent->spawnflags & 1 ) )
	{
		if ( ent->spawnflags & 16 )
		{//NPCs only
			return qfalse;
		}
		if ( ent->NPC_targetname && ent->NPC_targetname[0]
			&& ( !self->script_targetname || Q_stricmp( ent->NPC_targetname, self->script_targetname ) ) )
		{
			return qfalse;
		}
	}
	return qtrue;
}

/*
==============
Bot_WantsItem
==============
*/
static qboolean Bot_WantsItem( gentity_t *self, gentity_t *ent )
{
	return (qboolean)( ent->s.eType == ET_ITEM
		&& ent->item
		&& !( ent->s.eFlags & EF_NODRAW )
		&& !( ent->svFlags & SVF_INACTIVE )
		&& !( ent->item->giType == IT_WEAPON && ent->item->giTag == WP_SABER )	//always grabbable, mostly dropped by enemies
		&& BG_CanItemBeGrabbed( &ent->s, &self->client->ps ) );
}

/*
==============
Bot_WantsUse
==============
*/
static qboolean Bot_WantsUse( gentity_t *ent )
{
	if ( ent->client || ent->s.eType == ET_ITEM || !ValidUseTarget( ent ) )
	{
		return qfalse;
	}
	//things that would take the controls away
	return (qboolean)( Q_stricmpn( ent->classname, "emplaced", 8 )
		&& Q_stricmpn( ent->classname, "misc_panel_turret", 17 )
		&& Q_stricmpn( ent->classname, "misc_atst", 9 )
		&& Q_stricmpn( ent->classname, "misc_camera", 11 ) );
}

/*
==============
Bot_ForcePower

The power that moves this, FP_FIRST (heal) if there's none
==============
*/
static int Bot_ForcePower( gentity_t *self, gentity_t *ent )
{
	const int *levels = self->client->ps.forcePowerLevel;

	if ( ( ent->svFlags & SVF_INACTIVE )
		|| ( ent->NPC_targetname && ( !self->targetname || Q_stricmp( ent->NPC_targetname, self->targetname ) ) ) )
	{
		return FP_FIRST;
	}
	if ( !Q_stricmp( "func_static", ent->classname ) )
	{
		if ( ( ent->spawnflags & 1/*F_PUSH*/ ) && levels[FP_PUSH] )
		{
			return FP_PUSH;
		}
		if ( ( ent->spawnflags & 2/*F_PULL*/ ) && levels[FP_PULL] )
		{
			return FP_PULL;
		}
	}
	else if ( !Q_stricmp( "func_door", ent->classname )
		&& ( ent->spawnflags & MOVER_FORCE_ACTIVATE )
		&& !( ent->spawnflags & MOVER_LOCKED )
		&& ( ent->moverState == MOVER_POS1 || ent->moverState == MOVER_POS2 ) )
	{//the power has to fit the direction it moves in, take turns
		const int power = ( botMap.used[ent->s.number] & 1 ) ? FP_PULL : FP_PUSH;
		return levels[power] ? power : FP_FIRST;
	}
	return FP_FIRST;
}

/*
==============
Bot_WantsBreak
==============
*/
static qboolean Bot_WantsBreak( gentity_t *self, gentity_t *ent )
{
	return (qboolean)( ent->bmodel
		&& ent->health > 0
		&& !( ent->svFlags & SVF_INACTIVE )
		&& !( ent->spawnflags & 1/*INVINCIBLE*/ )
		&& !Q_stricmp( "func_breakable", ent->classname )
		&& G_EntIsBreakable( ent->s.number, self ) );
}

/*
==============
Bot_LeadsToExit
==============
*/
static qboolean Bot_LeadsToExit( gentity_t *ent )
{
	gentity_t *target = ent->target ? G_Find( NULL, FOFS( targetname ), ent->target ) : NULL;

	return (qboolean)( target && !Q_stricmp( target->classname, "target_level_change" ) );
}

/*
==============
Bot_JumpApex

How high to jump to get from one place to another, 0 if that's too far for the player.
Holding the jump button lifts at about JUMP_VELOCITY up to the Force jump height.
==============
*/
static float Bot_JumpApex( gentity_t *self, const vec3_t from, const vec3_t to )
{
	const float	maxApex = forceJumpHeight[self->client->ps.forcePowerLevel[FP_LEVITATION]] + 24.0f;
	const float	up = to[2] - from[2];
	const float	dist = DistanceHorizontal( from, to );
	float		apex = Q_max( up + 24.0f, 40.0f );

	if ( up < -BOT_MAX_DROP )
	{
		return 0.0f;
	}
	for ( ; apex <= maxApex; apex += 24.0f )
	{
		const float airTime = apex / JUMP_VELOCITY + sqrtf( 2.0f * ( apex - up ) / g_gravity->value );
		if ( airTime * g_speed->value * 0.85f >= dist )
		{
			return apex;
		}
	}
	return 0.0f;
}

/*
==============
Bot_TestJump
==============
*/
static qboolean Bot_TestJump( gentity_t *self, const vec3_t from, const vec3_t to, float apex )
{
	vec3_t	points[4];

	VectorCopy( from, points[0] );
	VectorCopy( from, points[1] );
	VectorCopy( to, points[2] );
	VectorCopy( to, points[3] );
	points[1][2] = points[2][2] = from[2] + apex;

	for ( int i = 0; i < 3; i++ )
	{
		trace_t	tr;
		gi.trace( &tr, points[i], self->mins, self->maxs, points[i + 1], self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
		if ( tr.allsolid || tr.startsolid || ( i < 2 && tr.fraction < 1.0f ) )
		{
			return qfalse;
		}
		if ( i == 2 && tr.fraction < 1.0f && ( tr.endpos[2] - to[2] > 48.0f || tr.plane.normal[2] < MIN_WALK_NORMAL ) )
		{
			return qfalse;
		}
	}
	return Bot_SafeGround( self, to );
}

/*
==============
Bot_CanWalk

Quick test before Bot_TestWalk
==============
*/
static qboolean Bot_CanWalk( const vec3_t from, const vec3_t to )
{
	return (qboolean)( Distance( from, to ) < BOT_DIRECT_RANGE
		&& fabs( to[2] - from[2] ) < 32.0f + DistanceHorizontal( from, to ) * MIN_WALK_NORMAL );
}

/*
==============
Bot_ProbeWalk

Walks along the ground without moving. Returns how far it got and fills end.
==============
*/
static float Bot_ProbeWalk( gentity_t *self, const vec3_t from, const vec3_t dir, float range, qboolean crouch, vec3_t end )
{
	const float	step = 24.0f;
	float		dist = 0.0f;
	vec3_t		mins, maxs, stepMins;

	VectorCopy( self->mins, mins );
	VectorCopy( self->maxs, maxs );
	maxs[2] = crouch ? self->client->crouchheight : self->client->standheight;
	VectorCopy( mins, stepMins );
	stepMins[2] += STEPSIZE;
	VectorCopy( from, end );

	while ( dist < range )
	{
		const float	stepDist = Q_min( step, range - dist );
		vec3_t		next, down;
		trace_t		tr;

		VectorMA( end, stepDist, dir, next );
		next[2] = end[2];
		gi.trace( &tr, end, stepMins, maxs, next, self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
		if ( tr.allsolid || tr.startsolid || tr.fraction < 1.0f )
		{
			break;
		}
		//follow the ground
		VectorCopy( next, down );
		down[2] -= STEPSIZE * 1.5f;
		gi.trace( &tr, next, stepMins, maxs, down, self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
		if ( tr.allsolid || tr.startsolid )
		{
			break;
		}
		if ( tr.fraction == 1.0f )
		{//not a step up, so look for the floor with the feet
			VectorCopy( down, next );
			next[2] += STEPSIZE * 1.5f;
			gi.trace( &tr, next, mins, maxs, down, self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
			if ( tr.allsolid || tr.startsolid || tr.fraction == 1.0f )
			{
				break;
			}
			next[2] = tr.endpos[2];
		}
		else
		{
			next[2] = tr.endpos[2] + STEPSIZE;
		}
		if ( tr.plane.normal[2] < MIN_WALK_NORMAL || !Bot_SafeGround( self, next ) )
		{
			break;
		}
		VectorCopy( next, end );
		dist += stepDist;
	}
	return dist;
}

/*
==============
Bot_TestWalk
==============
*/
static qboolean Bot_TestWalk( gentity_t *self, const vec3_t from, const vec3_t to, qboolean crouch )
{
	vec3_t	dir, end;

	if ( !Bot_CanWalk( from, to ) )
	{
		return qfalse;
	}
	VectorSubtract( to, from, dir );
	dir[2] = 0;
	const float	dist = VectorNormalize( dir );
	return (qboolean)( Bot_ProbeWalk( self, from, dir, dist, crouch, end ) >= dist && fabs( end[2] - to[2] ) < 48.0f );
}

typedef struct botJump_s
{
	int		from;		// 0: the bot's place
	int		to;
	float	cost;
} botJump_t;

static bool Bot_CompareJumps( const botJump_t &a, const botJump_t &b )
{
	return a.cost < b.cost;
}

/*
==============
Bot_ChooseCrossing

NPCs don't get everywhere the player does. When there's nothing left to do on this part
of the graph, look for a walk, jump or drop to another one.
==============
*/
static void Bot_ChooseCrossing( gentity_t *self )
{
	std::vector<botJump_t>	jumps, starts;
	vec3_t					from, to;

	for ( int i = 1; i < botMap.numNodes; i++ )
	{
		if ( botMap.costs[i] != NAV::COST_NO_WAY || botMap.nodeBan[i] > level.time )
		{
			continue;
		}
		VectorCopy( NAV::GetNodePosition( i ), to );
		starts.clear();
		for ( int j = 0; j < botMap.numNodes; j++ )
		{
			if ( j && botMap.costs[j] < 0.0f )
			{
				continue;
			}
			VectorCopy( j ? NAV::GetNodePosition( j ) : self->currentOrigin, from );
			if ( Bot_CanWalk( from, to ) || Bot_JumpApex( self, from, to ) > 0.0f )
			{
				botJump_t	jump;
				jump.from = j;
				jump.to = i;
				jump.cost = ( j ? botMap.costs[j] : 0.0f ) + Distance( from, to ) * 2.0f + ( botMap.visited[i] ? 5000.0f : 0.0f );
				starts.push_back( jump );
			}
		}
		std::sort( starts.begin(), starts.end(), Bot_CompareJumps );
		jumps.insert( jumps.end(), starts.begin(), starts.begin() + Q_min( (int)starts.size(), BOT_JUMP_STARTS ) );
	}
	std::sort( jumps.begin(), jumps.end(), Bot_CompareJumps );

	for ( int tests = 0; tests < BOT_JUMP_TESTS && bot.jumpsTested < (int)jumps.size(); tests++, bot.jumpsTested++ )
	{
		const botJump_t &jump = jumps[bot.jumpsTested];

		VectorCopy( NAV::GetNodePosition( jump.to ), to );
		VectorCopy( jump.from ? NAV::GetNodePosition( jump.from ) : self->currentOrigin, from );
		const qboolean	crouch = (qboolean)!Bot_TestWalk( self, from, to, qfalse );
		const bool		walk = !crouch || Bot_TestWalk( self, from, to, qtrue );
		const float		apex = walk ? 0.0f : Bot_JumpApex( self, from, to );
		if ( walk || ( apex > 0.0f && Bot_TestJump( self, from, to, apex ) ) )
		{
			bot.goal.type = GOAL_CROSS;
			bot.goal.id = jump.to;
			bot.goal.node = jump.from;
			bot.goal.jumpApex = apex;
			bot.goal.crouch = (qboolean)( walk && crouch );
			VectorCopy( from, bot.goal.spot );
			VectorCopy( to, bot.goal.jumpDest );
			bot.jumpsTested = 0;
			return;
		}
	}
	if ( bot.jumpsTested >= (int)jumps.size() )
	{//tried them all, start over next time
		bot.jumpsTested = 0;
	}
}

/*
==============
Bot_ChooseWander

Nothing on the graph can be reached: go or jump somewhere else nearby, away from where
we've been and towards the closest place we haven't seen
==============
*/
static void Bot_ChooseWander( gentity_t *self )
{
	const float	distances[] = { 96.0f, 192.0f, 288.0f };
	const int	directions = 16;
	const float	maxApex = forceJumpHeight[self->client->ps.forcePowerLevel[FP_LEVITATION]] + 24.0f;
	vec3_t		target;
	float		best = 0.0f, targetDist = 0.0f;
	qboolean	found = qfalse;

	for ( int i = 1; i < botMap.numNodes; i++ )
	{
		if ( botMap.costs[i] != NAV::COST_NO_NODE && !botMap.visited[i] )
		{
			const float dist = Distance( NAV::GetNodePosition( i ), self->currentOrigin );
			if ( targetDist == 0.0f || dist < targetDist )
			{
				targetDist = dist;
				VectorCopy( NAV::GetNodePosition( i ), target );
			}
		}
	}

	VectorCopy( self->currentOrigin, bot.trail[bot.trailPos] );
	bot.trailPos = ( bot.trailPos + 1 ) % BOT_TRAIL;

	for ( int i = 0; i < directions * ( 1 + (int)ARRAY_LEN( distances ) ); i++ )
	{
		const vec3_t	angles = { 0, ( i % directions ) * 360.0f / directions, 0 };
		const int		ring = i / directions;
		qboolean		crouch = qfalse;
		float			apex = 0.0f, dist;
		vec3_t			pos, dir;

		AngleVectors( angles, dir, NULL, NULL );
		if ( !ring )
		{//walk that way as far as possible
			dist = Bot_ProbeWalk( self, self->currentOrigin, dir, BOT_DIRECT_RANGE, qfalse, pos );
			if ( dist < 72.0f )
			{
				crouch = qtrue;
				dist = Bot_ProbeWalk( self, self->currentOrigin, dir, BOT_DIRECT_RANGE, qtrue, pos );
				if ( dist < 72.0f )
				{
					continue;
				}
			}
		}
		else
		{//jump to the ground there, starting from as high as we can
			trace_t	tr;

			dist = distances[ring - 1];
			VectorCopy( self->currentOrigin, pos );
			pos[2] += maxApex;
			gi.trace( &tr, self->currentOrigin, self->mins, self->maxs, pos, self->s.number, MASK_PLAYERSOLID, (EG2_Collision)0, 0 );
			VectorMA( tr.endpos, dist, dir, pos );
			if ( !Bot_DropToFloor( self, pos, maxApex + BOT_MAX_DROP ) )
			{
				continue;
			}
			apex = Bot_JumpApex( self, self->currentOrigin, pos );
			if ( apex <= 0.0f || !Bot_TestJump( self, self->currentOrigin, pos, apex ) )
			{
				continue;
			}
		}

		float score = dist * 0.5f + Q_flrand( 0.0f, 50.0f );
		if ( targetDist > 0.0f )
		{
			score += targetDist - Distance( pos, target );
		}
		for ( int j = 0; j < BOT_TRAIL; j++ )
		{
			score -= Q_max( 0.0f, 200.0f - Distance( pos, bot.trail[j] ) );
		}
		if ( !found || score > best )
		{
			found = qtrue;
			best = score;
			bot.goal.type = GOAL_CROSS;
			bot.goal.jumpApex = apex;
			bot.goal.crouch = crouch;
			VectorCopy( self->currentOrigin, bot.goal.spot );
			VectorCopy( pos, bot.goal.jumpDest );
		}
	}
}

/*
==============
Bot_ChooseGoal
==============
*/
static void Bot_ChooseGoal( gentity_t *self )
{
	float		best = -1.0f;
	botGoal_t	goal;

	memset( &bot.goal, 0, sizeof( bot.goal ) );
	botMap.numNodes = NAV::CostsToAllNodes( self, NAV::GetNearestNode( self, true ), botMap.costs, BOT_MAX_NODES );

	for ( int i = MAX_CLIENTS; i < globals.num_entities; i++ )
	{
		gentity_t	*ent = &g_entities[i];
		float		cost, bias;

		if ( !PInUse( i ) || botMap.entBan[i] > level.time )
		{
			continue;
		}
		memset( &goal, 0, sizeof( goal ) );
		goal.id = i;

		if ( Bot_WantsTrigger( self, ent ) )
		{
			goal.type = GOAL_TRIGGER;
			bias = Bot_LeadsToExit( ent ) ? 1500.0f : 0.0f;	//look around first
			cost = Bot_TriggerCost( self, ent, goal.spot, &goal.node );
		}
		else if ( Bot_WantsItem( self, ent ) )
		{
			goal.type = GOAL_ITEM;
			bias = ( self->health < 50 && ent->item->giType == IT_HEALTH ) ? -1000.0f : 200.0f;
			VectorCopy( ent->currentOrigin, goal.spot );
			cost = Bot_SpotCost( self, goal.spot, &goal.node );
		}
		else if ( Bot_WantsUse( ent ) )
		{
			goal.type = GOAL_USE;
			bias = 200.0f + 1000.0f * botMap.used[i];
			cost = Bot_UseCost( self, ent, 12.0f, goal.spot, &goal.node );
		}
		else if ( Bot_ForcePower( self, ent ) != FP_FIRST )
		{
			goal.type = GOAL_FORCE;
			bias = 500.0f + 1000.0f * botMap.used[i];
			cost = Bot_UseCost( self, ent, 100.0f, goal.spot, &goal.node );
		}
		else if ( Bot_WantsBreak( self, ent ) )
		{//only the ones that do something are worth a detour
			goal.type = GOAL_BREAK;
			bias = ent->target ? 500.0f : 4000.0f;
			cost = Bot_UseCost( self, ent, 24.0f, goal.spot, &goal.node );
		}
		else
		{
			continue;
		}

		if ( cost >= 0.0f )
		{
			cost = Q_max( cost + bias, 0.0f );
			if ( best < 0.0f || cost < best )
			{
				best = cost;
				bot.goal = goal;
			}
		}
	}

	for ( int i = 1; i < botMap.numNodes; i++ )
	{
		if ( botMap.costs[i] >= 0.0f && !botMap.visited[i] && botMap.nodeBan[i] <= level.time )
		{
			const float cost = botMap.costs[i] + 300.0f;
			if ( best < 0.0f || cost < best )
			{
				best = cost;
				bot.goal.type = GOAL_EXPLORE;
				bot.goal.id = bot.goal.node = i;
				VectorCopy( NAV::GetNodePosition( i ), bot.goal.spot );
			}
		}
	}

	if ( bot.goal.type == GOAL_NONE )
	{
		Bot_ChooseCrossing( self );
	}
	if ( bot.goal.type == GOAL_NONE && !bot.jumpsTested )
	{
		Bot_ChooseWander( self );
	}

	bot.goal.startTime = bot.stuckTime = bot.pacingTime = level.time;
	VectorCopy( self->currentOrigin, bot.stuckOrigin );
	VectorCopy( self->currentOrigin, bot.pacingOrigin );
	TIMER_Set( self, "SafeToGoToDURATION", 0 );	//was for the way to the old goal
	TIMER_Set( self, "SafeToGoToCHECK", 0 );

	if ( g_developer->integer && bot.goal.type != GOAL_NONE )
	{
		static const char *names[] = { "none", "item", "trigger", "use", "force", "break", "explore", "cross" };
		gi.Printf( "AI mode %d: goal %s %d (%s) at %s, cost %.0f\n", level.time, names[bot.goal.type], bot.goal.id,
			bot.goal.type >= GOAL_EXPLORE ? "" : g_entities[bot.goal.id].classname,
			vtos( bot.goal.spot ), best );
	}
}

/*
==============
Bot_EndGoal
==============
*/
static void Bot_EndGoal( int banTime )
{
	if ( banTime )
	{
		if ( bot.goal.type >= GOAL_EXPLORE )
		{
			botMap.nodeBan[bot.goal.id] = level.time + banTime;
		}
		else if ( bot.goal.type != GOAL_NONE )
		{
			botMap.entBan[bot.goal.id] = level.time + banTime;
		}
	}
	bot.goal.type = GOAL_NONE;
}

/*
==============
Bot_GoalDone
==============
*/
static qboolean Bot_GoalDone( gentity_t *self )
{
	gentity_t *ent = &g_entities[bot.goal.id];

	switch ( bot.goal.type )
	{
	case GOAL_ITEM:
		return (qboolean)( !ent->inuse || !Bot_WantsItem( self, ent ) );
	case GOAL_TRIGGER:
		return (qboolean)( !ent->inuse || !Bot_WantsTrigger( self, ent ) );
	case GOAL_USE:
		return (qboolean)( !ent->inuse || !Bot_WantsUse( ent ) );
	case GOAL_FORCE:
		return (qboolean)( !ent->inuse || Bot_ForcePower( self, ent ) == FP_FIRST );
	case GOAL_BREAK:
		return (qboolean)( !ent->inuse || !Bot_WantsBreak( self, ent ) );
	case GOAL_EXPLORE:
		return (qboolean)botMap.visited[bot.goal.id];
	case GOAL_CROSS:
		return qfalse;
	default:
		return qtrue;
	}
}

//===========================================================================
// moving
//===========================================================================

/*
==============
Bot_MoveTo

Returns false if there's no way
==============
*/
static qboolean Bot_MoveTo( const vec3_t spot, NAV::TNodeHandle node, float radius )
{
	bool	moved;
	vec3_t	pos;

	VectorCopy( spot, pos );
	STEER::Activate( NPC );
	moved = STEER::GoTo( NPC, pos, radius );
	if ( !moved && node != WAYPOINT_NONE )
	{
		moved = NAV::GoTo( NPC, node );
	}
	if ( !moved )
	{
		vec3_t	dir;

		VectorSubtract( pos, NPC->currentOrigin, dir );
		dir[2] = 0;
		if ( VectorNormalize( dir ) < BOT_DIRECT_RANGE )
		{
			STEER::Seek( NPC, pos );
			STEER::AvoidCollisions( NPC );
			moved = true;
		}
		else
		{
			STEER::Stop( NPC );
		}
	}
	STEER::DeActivate( NPC, &ucmd );
	return (qboolean)moved;
}

/*
==============
Bot_Unstick

Called while the bot wants to move. Returns false when it has tried everything.
==============
*/
static qboolean Bot_Unstick( void )
{
	if ( Distance( NPC->currentOrigin, bot.pacingOrigin ) > BOT_PACING_DIST )
	{
		VectorCopy( NPC->currentOrigin, bot.pacingOrigin );
		bot.pacingTime = level.time;
	}
	else if ( level.time - bot.pacingTime > 8000 )
	{
		return qfalse;
	}
	if ( DistanceSquared( NPC->currentOrigin, bot.stuckOrigin ) > BOT_STUCK_DIST * BOT_STUCK_DIST )
	{
		VectorCopy( NPC->currentOrigin, bot.stuckOrigin );
		bot.stuckTime = level.time;
		return qtrue;
	}

	const int stuckFor = level.time - bot.stuckTime;
	if ( stuckFor > 6000 )
	{
		return qfalse;
	}
	if ( stuckFor > 700 )
	{//something to break in the way?
		vec3_t	forward, end;
		trace_t	tr;

		AngleVectors( NPC->client->ps.viewangles, forward, NULL, NULL );
		VectorMA( NPC->currentOrigin, 64.0f, forward, end );
		gi.trace( &tr, NPC->currentOrigin, NPC->mins, NPC->maxs, end, NPC->s.number, MASK_SHOT, (EG2_Collision)0, 0 );
		if ( G_EntIsBreakable( tr.entityNum, NPC ) )
		{
			ucmd.buttons |= BUTTON_ATTACK;
			return qtrue;
		}
	}
	if ( stuckFor > 1500 )
	{
		if ( bot.strafeTime < level.time )
		{
			bot.strafeTime = level.time + 600;
			bot.strafeDir = Q_irand( 0, 1 ) ? 127 : -127;
		}
		VectorClear( NPC->client->ps.moveDir );
		ucmd.forwardmove = 127;
		ucmd.rightmove = bot.strafeDir;
		if ( ( stuckFor % 1000 ) < 500 )
		{
			ucmd.upmove = 127;
		}
	}
	return qtrue;
}

/*
==============
Bot_Cross

From the goal's spot to its jumpDest
==============
*/
static void Bot_Cross( void )
{
	const int		airTime = level.time - bot.goal.arriveTime;
	const float		height = NPC->currentOrigin[2] - bot.goal.spot[2];
	const bool		grounded = NPC->client->ps.groundEntityNum != ENTITYNUM_NONE;
	const bool		walk = bot.goal.jumpApex <= 0.0f;
	vec3_t			dir, angles;

	if ( walk ? ( DistanceHorizontal( NPC->currentOrigin, bot.goal.jumpDest ) < 24.0f || !Bot_Unstick() )
		: ( airTime > 400 && ( grounded || airTime > 4000 ) ) )
	{//there, or not
		NPC->waypoint = WAYPOINT_NONE;	//look for a new one here
		Bot_EndGoal( BOT_BAN_TIME );
		return;
	}

	VectorSubtract( bot.goal.jumpDest, NPC->currentOrigin, dir );
	dir[2] = 0;
	const float	dist = VectorNormalize( dir );
	vectoangles( dir, angles );
	if ( dist > 24.0f )
	{
		NPCInfo->desiredYaw = angles[YAW];
	}

	if ( airTime < 150 && !walk )
	{//turn there with the jump button released
		return;
	}

	//go there and stop above it
	const float	speed = DotProduct( NPC->client->ps.velocity, dir );
	VectorCopy( dir, NPC->client->ps.moveDir );
	NPC->client->ps.speed = g_speed->value;
	if ( !grounded && dist < speed * 0.2f )
	{
		VectorScale( dir, -1.0f, NPC->client->ps.moveDir );
	}
	if ( bot.goal.crouch )
	{
		ucmd.upmove = -127;
	}
	else if ( !walk && height < bot.goal.jumpApex - 32.0f && ( airTime < 500 || NPC->client->ps.velocity[2] > 0.0f ) )
	{
		ucmd.upmove = 127;
	}
}

/*
==============
Bot_CrossToNext

The way has a jump that NPC_TryJump can't do, or something NPCs don't get stuck on:
get to the next point of the path as if there was no path
==============
*/
static qboolean Bot_CrossToNext( void )
{
	vec3_t	next;

	if ( Distance( NPC->currentOrigin, bot.crossOrigin ) > BOT_PACING_DIST )
	{
		VectorCopy( NPC->currentOrigin, bot.crossOrigin );
		bot.crossTries = 0;
	}
	if ( bot.crossTries >= 3 || !NAV::HasPath( NPC ) || NPC->client->ps.groundEntityNum == ENTITYNUM_NONE )
	{
		return qfalse;
	}
	bot.crossTries++;

	VectorCopy( NAV::NextPosition( NPC ), next );
	const float	apex = Bot_JumpApex( NPC, NPC->currentOrigin, next );
	if ( apex <= 0.0f || !Bot_TestJump( NPC, NPC->currentOrigin, next, apex ) )
	{
		return qfalse;
	}
	memset( &bot.goal, 0, sizeof( bot.goal ) );
	bot.goal.type = GOAL_CROSS;
	bot.goal.jumpApex = apex;
	bot.goal.startTime = bot.goal.arriveTime = level.time;
	VectorCopy( NPC->currentOrigin, bot.goal.spot );
	VectorCopy( next, bot.goal.jumpDest );
	return qtrue;
}

/*
==============
Bot_Travel

No enemies around: go on with the level
==============
*/
static void Bot_Travel( void )
{
	NPCInfo->stats.yawSpeed = 60;

	if ( Bot_GoalDone( NPC ) )
	{
		Bot_EndGoal( 0 );
	}
	else if ( level.time - bot.goal.startTime > BOT_GOAL_TIMEOUT )
	{
		Bot_EndGoal( BOT_BAN_TIME );
	}
	if ( bot.goal.type == GOAL_NONE )
	{
		if ( NPC->client->ps.groundEntityNum == ENTITYNUM_NONE )
		{//falling, or caught between slopes
			if ( !Bot_Unstick() )
			{
				bot.stuckTime = bot.pacingTime = level.time;
				NPCInfo->desiredYaw = AngleNormalize360( NPCInfo->desiredYaw + Q_irand( 60, 300 ) );
			}
			return;
		}
		if ( level.time < bot.nextGoalTime )
		{
			return;
		}
		bot.nextGoalTime = level.time + 500;
		Bot_ChooseGoal( NPC );
		if ( bot.goal.type == GOAL_NONE )
		{
			if ( bot.jumpsTested )
			{//in the middle of a search
				bot.nextGoalTime = level.time;
			}
			return;
		}
	}

	if ( bot.goal.type == GOAL_CROSS && ( bot.goal.arriveTime || bot.goal.node == WAYPOINT_NONE ) )
	{
		if ( !bot.goal.arriveTime )
		{
			bot.goal.arriveTime = level.time;
		}
		Bot_Cross();
		return;
	}

	gentity_t	*ent = &g_entities[bot.goal.id];
	vec3_t		delta;

	VectorSubtract( bot.goal.spot, NPC->currentOrigin, delta );
	const float	radius = 16.0f;
	const bool	there = fabs( delta[2] ) < 64.0f && DistanceHorizontalSquared( bot.goal.spot, NPC->currentOrigin ) < radius * radius;

	if ( there )
	{
		if ( !bot.goal.arriveTime )
		{
			bot.goal.arriveTime = level.time;
		}
		else if ( level.time - bot.goal.arriveTime > 3000 )
		{//nothing happened
			Bot_EndGoal( BOT_BAN_TIME );
			return;
		}
	}
	else
	{
		if ( Bot_MoveTo( bot.goal.spot, bot.goal.node, radius ) )
		{
			bot.movedTime = level.time;
		}
		if ( ( bot.movedTime != level.time || level.time - bot.pacingTime > 2500 ) && Bot_CrossToNext() )
		{
			return;
		}
		if ( level.time - Q_max( bot.movedTime, bot.goal.startTime ) > 2500 || !Bot_Unstick() )
		{
			Bot_EndGoal( BOT_BAN_TIME );
			return;
		}
	}

	if ( bot.goal.type == GOAL_TRIGGER )
	{
		if ( ( ent->spawnflags & 2 ) && VectorLengthSquared( ent->movedir ) > 0.0f
			&& ( there || G_BoundsOverlap( NPC->absmin, NPC->absmax, ent->absmin, ent->absmax ) ) )
		{//has to look in a certain direction
			vec3_t	angles;
			vectoangles( ent->movedir, angles );
			NPCInfo->desiredYaw = angles[YAW];
			NPCInfo->desiredPitch = AngleNormalize180( angles[PITCH] );
		}
		if ( G_BoundsOverlap( NPC->absmin, NPC->absmax, ent->absmin, ent->absmax ) )
		{
			if ( ent->spawnflags & 4 )
			{
				ucmd.buttons |= BUTTON_USE;
			}
			if ( ent->spawnflags & 8 )
			{
				ucmd.buttons |= BUTTON_ATTACK;
			}
		}
	}
	else if ( bot.goal.type != GOAL_ITEM && bot.goal.type != GOAL_EXPLORE && ( there || VectorLengthSquared( delta ) < 48.0f * 48.0f ) )
	{
		const float	reach = ( bot.goal.type == GOAL_FORCE ) ? 256.0f : USE_DISTANCE;
		vec3_t		center, forward, end;
		trace_t		tr;

		VectorAdd( ent->absmin, ent->absmax, center );
		VectorScale( center, 0.5f, center );
		center[2] = Com_Clamp( ent->absmin[2] + 4.0f, ent->absmax[2] - 4.0f, NPC->client->renderInfo.eyePoint[2] );
		VectorSubtract( center, NPC->client->renderInfo.eyePoint, delta );
		vectoangles( delta, end );
		NPCInfo->desiredYaw = end[YAW];
		NPCInfo->desiredPitch = AngleNormalize180( end[PITCH] );

		//the test TryUse will make
		AngleVectors( NPC->client->ps.viewangles, forward, NULL, NULL );
		VectorMA( NPC->client->renderInfo.eyePoint, reach, forward, end );
		gi.trace( &tr, NPC->client->renderInfo.eyePoint, vec3_origin, vec3_origin, end, NPC->s.number,
			MASK_OPAQUE|CONTENTS_SOLID|CONTENTS_TERRAIN|CONTENTS_BODY|CONTENTS_ITEM|CONTENTS_CORPSE, G2_NOCOLLIDE, 10 );
		if ( bot.goal.type == GOAL_BREAK )
		{
			if ( there )
			{
				bot.goal.arriveTime = Q_max( bot.goal.arriveTime, level.time - 1000 );	//until it's broken or the goal times out
				ucmd.buttons |= BUTTON_ATTACK;
			}
		}
		else if ( tr.entityNum == ent->s.number )
		{
			if ( bot.goal.type == GOAL_USE )
			{
				ucmd.buttons |= BUTTON_USE;
			}
			else
			{
				const int power = Bot_ForcePower( NPC, ent );
				if ( !WP_ForcePowerUsable( NPC, (forcePowers_t)power, 0 ) )
				{
					return;
				}
				ForceThrow( NPC, (qboolean)( power == FP_PULL ) );
			}
			botMap.used[ent->s.number]++;
			Bot_EndGoal( BOT_BAN_TIME );
			bot.nextGoalTime = level.time + 1500;	//let it do its work
		}
	}
}

//===========================================================================
// fighting
//===========================================================================

/*
==============
Bot_ChooseEnemy
==============
*/
static void Bot_ChooseEnemy( gentity_t *self )
{
	gentity_t	*best = NULL;
	float		bestDist = 0.0f;
	gentity_t	*old = self->enemy;

	if ( old && ( !old->inuse || old->health <= 0 || !G_ValidEnemy( self, old ) || botMap.entBan[old->s.number] > level.time ) )
	{
		old = NULL;
	}

	for ( int i = MAX_CLIENTS; i < globals.num_entities; i++ )
	{
		gentity_t *ent = &g_entities[i];

		if ( !PInUse( i )
			|| ent->health <= 0
			|| !ent->takedamage
			|| ( ent->s.eFlags & EF_NODRAW )
			|| botMap.entBan[i] > level.time
			|| ( ent->client && ent->client->NPC_class == CLASS_VEHICLE )
			|| !G_ValidEnemy( self, ent ) )
		{
			continue;
		}

		vec3_t	center;
		VectorAdd( ent->absmin, ent->absmax, center );
		VectorScale( center, 0.5f, center );
		float dist = Distance( self->currentOrigin, center );
		if ( dist > BOT_ENEMY_RANGE )
		{
			continue;
		}
		if ( ent == old )
		{//don't switch all the time
			dist *= 0.6f;
		}
		if ( ( !best || dist < bestDist )
			&& gi.inPVS( self->currentOrigin, center )
			&& G_ClearLOS( self, self->client->renderInfo.eyePoint, center ) )
		{
			best = ent;
			bestDist = dist;
		}
	}

	if ( best )
	{
		bot.enemySeenTime = level.time;
	}
	else if ( old && level.time - bot.enemySeenTime < BOT_ENEMY_MEMORY )
	{
		best = old;
	}

	if ( best && best == old )
	{
		if ( best->health < bot.enemyHealth )
		{
			bot.enemyHurtTime = level.time;
		}
		else if ( level.time - bot.enemyHurtTime > BOT_ENEMY_GIVE_UP )
		{
			botMap.entBan[best->s.number] = level.time + BOT_BAN_TIME;
			best = NULL;
		}
	}
	else if ( best )
	{
		bot.enemyHurtTime = level.time;
	}

	if ( best )
	{
		bot.enemyHealth = best->health;
		if ( best != self->enemy )
		{
			G_SetEnemy( self, best );
		}
	}
	else
	{
		self->enemy = NULL;
	}
}

/*
==============
Bot_ChooseWeapon
==============
*/
static int Bot_ChooseWeapon( gentity_t *self, gentity_t *enemy )
{
	static const int	guns[] = { WP_REPEATER, WP_BLASTER, WP_BOWCASTER, WP_FLECHETTE, WP_DISRUPTOR, WP_BLASTER_PISTOL, WP_BRYAR_PISTOL };
	playerState_t		*ps = &self->client->ps;
	const bool			saber = ( ps->stats[STAT_WEAPONS] & ( 1 << WP_SABER ) ) != 0;

	if ( ps->saberInFlight )
	{//comes back on its own
		return WP_SABER;
	}
	if ( saber && ( !enemy || level.time - bot.enemyHurtTime < 5000 ) )
	{
		return WP_SABER;
	}
	if ( enemy || !saber )
	{
		for ( size_t i = 0; i < ARRAY_LEN( guns ); i++ )
		{
			if ( ( ps->stats[STAT_WEAPONS] & ( 1 << guns[i] ) )
				&& ps->ammo[weaponData[guns[i]].ammoIndex] >= weaponData[guns[i]].energyPerShot )
			{
				return guns[i];
			}
		}
	}
	return saber ? WP_SABER : ps->weapon;
}

/*
==============
Bot_GunFight
==============
*/
static void Bot_GunFight( gentity_t *enemy )
{
	vec3_t	target, dir, angles;

	NPCInfo->stats.yawSpeed = 120;

	VectorAdd( enemy->absmin, enemy->absmax, target );
	VectorScale( target, 0.5f, target );
	const float	dist = Distance( target, NPC->currentOrigin );
	const bool	clear = G_ClearLOS( NPC, NPC->client->renderInfo.eyePoint, target ) != qfalse;

	if ( !clear || dist > ( NPC->client->ps.weapon == WP_MELEE ? 40.0f : 700.0f ) )
	{
		Bot_MoveTo( enemy->currentOrigin, NAV::GetNearestNode( enemy ), 32.0f );
		Bot_Unstick();
	}
	else
	{
		if ( bot.strafeTime < level.time )
		{
			bot.strafeTime = level.time + Q_irand( 500, 1500 );
			bot.strafeDir = Q_irand( -1, 1 ) * 127;
		}
		ucmd.rightmove = bot.strafeDir;
	}

	if ( !clear )
	{
		return;		//look where we're going
	}

	if ( enemy->client && NPC->client->ps.weapon != WP_DISRUPTOR )
	{//shots need time to get there
		VectorMA( target, dist / BOT_SHOT_SPEED, enemy->client->ps.velocity, target );
	}
	VectorSubtract( target, NPC->client->renderInfo.eyePoint, dir );
	vectoangles( dir, angles );
	NPCInfo->desiredYaw = angles[YAW];
	NPCInfo->desiredPitch = AngleNormalize180( angles[PITCH] );

	if ( fabs( AngleDelta( angles[YAW], NPC->client->ps.viewangles[YAW] ) ) < 5.0f
		&& fabs( AngleDelta( angles[PITCH], NPC->client->ps.viewangles[PITCH] ) ) < 5.0f )
	{
		ucmd.buttons |= BUTTON_ATTACK;
	}
}

/*
==============
Bot_Heal
==============
*/
static void Bot_Heal( gentity_t *self )
{
	playerState_t *ps = &self->client->ps;

	if ( self->health < 35 && ps->inventory[INV_BACTA_CANISTER] > 0 )
	{
		ItemUse_Bacta( self );
	}
	else if ( self->health < ps->stats[STAT_MAX_HEALTH] * 0.6f
		&& ( ps->forcePowersKnown & ( 1 << FP_HEAL ) )
		&& !( ps->forcePowersActive & ( 1 << FP_HEAL ) )
		&& ( !self->enemy || ps->forcePowerLevel[FP_HEAL] > FORCE_LEVEL_1 )	//level 1 has to stand still
		&& TIMER_Done( self, "playerBotHeal" ) )
	{
		TIMER_Set( self, "playerBotHeal", 3000 );
		ForceHeal( self );
	}
}

//===========================================================================
// the usercmd
//===========================================================================

/*
==============
Bot_Decide

Fills bot.cmd and bot.viewTo
==============
*/
static void Bot_Decide( gentity_t *self )
{
	playerState_t	*ps = &self->client->ps;
	const float		speed = ps->speed;
	const int		weapon = Bot_ChooseWeapon( self, self->enemy );

	SaveNPCGlobals();
	self->NPC = &bot.npc;
	SetNPCGlobals( self );
	VectorClear( ps->moveDir );

	//doing nothing means looking where we look
	for ( int i = 0; i < 3; i++ )
	{
		ucmd.angles[i] = ANGLE2SHORT( ps->viewangles[i] ) - ps->delta_angles[i];
	}
	NPCInfo->desiredPitch = 0.0f;
	if ( ps->forcePowerLevel[FP_LEVITATION] > FORCE_LEVEL_0 )
	{
		NPCInfo->scriptFlags |= SCF_NAV_CAN_JUMP;
	}
	else
	{
		NPCInfo->scriptFlags &= ~SCF_NAV_CAN_JUMP;
	}

	if ( self->s.eFlags & (EF_HELD_BY_RANCOR|EF_HELD_BY_WAMPA|EF_HELD_BY_SAND_CREATURE) )
	{//hit it until it lets go
		if ( ( level.time / BOT_DECISION_MSEC ) & 1 )
		{
			ucmd.buttons |= BUTTON_ATTACK;
		}
	}
	else
	{
		Bot_ChooseEnemy( self );
		Bot_Heal( self );

		if ( self->enemy && ps->weapon == WP_SABER )
		{
			NPCInfo->stats.yawSpeed = 120;
			if ( bot.leapCheckTime <= level.time )
			{
				bot.leapCheckTime = level.time + 200;
				if ( Bot_RoomToLeap( self ) )
				{
					NPCInfo->scriptFlags &= ~SCF_NO_ACROBATICS;
				}
				else
				{
					NPCInfo->scriptFlags |= SCF_NO_ACROBATICS;
				}
			}
			if ( !NPC_JumpBackingUp() )
			{
				NPC_BSJedi_Default();
			}
		}
		else
		{
			NPCInfo->scriptFlags &= ~SCF_NO_ACROBATICS;
			if ( NPC_Jumping() || NPC_JumpBackingUp() )
			{//in the middle of it
			}
			else if ( self->enemy )
			{
				Bot_GunFight( self->enemy );
			}
			else if ( !( ps->forcePowersActive & ( 1 << FP_HEAL ) ) || ps->forcePowerLevel[FP_HEAL] > FORCE_LEVEL_1 )
			{
				Bot_Travel();
			}
			NPC_UpdateAngles( qtrue, qtrue );
		}
	}

	VectorCopy( ps->viewangles, bot.viewFrom );
	for ( int i = 0; i < 2; i++ )
	{
		bot.viewTo[i] = SHORT2ANGLE( (short)( ucmd.angles[i] + ps->delta_angles[i] ) );
	}
	bot.viewTo[ROLL] = ps->viewangles[ROLL];

	//NPCs move by direction and speed, the player by keys
	if ( !VectorCompare( ps->moveDir, vec3_origin ) )
	{
		vec3_t	angles, forward, right;
		const float	keys = 127.0f * Com_Clamp( 0.0f, 1.0f, ps->speed / g_speed->value );

		VectorSet( angles, 0, bot.viewTo[YAW], 0 );
		AngleVectors( angles, forward, right, NULL );
		ucmd.forwardmove = (signed char)( DotProduct( ps->moveDir, forward ) * keys );
		ucmd.rightmove = (signed char)( DotProduct( ps->moveDir, right ) * keys );
		ucmd.buttons &= ~BUTTON_WALKING;
	}
	if ( !( bot.goal.type == GOAL_CROSS && bot.goal.arriveTime && bot.goal.jumpApex > 0.0f ) && !NPCInfo->jumpTime )
	{
		Bot_KeepOffLedges( bot.viewTo[YAW] );
	}
	VectorClear( ps->moveDir );
	ps->speed = speed;

	bot.cmd = ucmd;
	bot.cmd.weapon = weapon;

	self->NPC = NULL;
	RestoreNPCGlobals();
}

/*
==============
G_PlayerBotThink

Called with every command of the player before the game uses it
==============
*/
void G_PlayerBotThink( gentity_t *self, usercmd_t *cmd )
{
	Bot_MarkVisited( self );

	if ( !g_playerBot->integer || !Bot_CanControl( self ) )
	{
		bot.active = qfalse;
		return;
	}
	if ( !bot.active )
	{
		Bot_Start( self, cmd );
	}

	if ( level.time - bot.decisionTime >= BOT_DECISION_MSEC || level.time < bot.decisionTime )
	{
		bot.decisionTime = level.time;
		bot.turnStart = bot.lastCmdTime;
		Bot_Decide( self );
	}
	bot.lastCmdTime = cmd->serverTime;

	//The client keeps counting its own angles, so the turning goes into the difference between
	//those and the view. That way the view stays where it is when the bot is switched off.
	const float	turned = Com_Clamp( 0.0f, 1.0f, (float)( cmd->serverTime - bot.turnStart ) / BOT_DECISION_MSEC );
	for ( int i = 0; i < 3; i++ )
	{
		const float angle = bot.viewFrom[i] + AngleDelta( bot.viewTo[i], bot.viewFrom[i] ) * turned;
		self->client->ps.delta_angles[i] = ANGLE2SHORT( angle ) - cmd->angles[i];
	}

	cmd->buttons = bot.cmd.buttons;
	cmd->forwardmove = bot.cmd.forwardmove;
	cmd->rightmove = bot.cmd.rightmove;
	cmd->upmove = bot.cmd.upmove;
	cmd->generic_cmd = 0;
	cmd->weapon = bot.cmd.weapon;
	cg.weaponSelect = bot.cmd.weapon;
}
